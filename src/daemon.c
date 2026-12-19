/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sd-event.h"
#include "sd-id128.h"

#include "alloc-util.h"
#include "fd-util.h"
#include "fs-util.h"
#include "id128-util.h"
#include "io-util.h"
#include "log.h"
#include "manager.h"
#include "mkdir.h"
#include "path-util.h"
#include "signal-util.h"
#include "socket-util-lite.h"
#include "string-util.h"
#include "strv.h"

static int manager_setup_machine_id(void) {
        _cleanup_close_ int fd = -EBADF;
        sd_id128_t id;
        int r;

        fd = open("/etc/machine-id", O_RDWR|O_CREAT|O_CLOEXEC|O_NOCTTY, 0444);
        if (fd < 0) {
                if (IN_SET(errno, EROFS, EACCES, EPERM)) {
                        log_warning_errno(errno, "Cannot initialize /etc/machine-id; dbus-broker may fail: %m");
                        return 0;
                }
                return -errno;
        }
        r = id128_read_fd(fd, ID128_FORMAT_PLAIN|ID128_REFUSE_NULL, &id);
        if (r >= 0)
                return 0;
        if (!IN_SET(r, -ENOMEDIUM, -ENOPKG))
                return r;
        r = sd_id128_randomize(&id);
        if (r < 0)
                return r;
        if (lseek(fd, 0, SEEK_SET) < 0 || ftruncate(fd, 0) < 0)
                return -errno;
        r = id128_write_fd(fd, ID128_FORMAT_PLAIN|ID128_SYNC_ON_WRITE, id);
        if (r < 0)
                return r;
        log_info("Initialized machine ID from random generator.");
        return 0;
}

static int on_journal_drain(
                sd_event_source *s _unused_,
                int fd,
                uint32_t revents _unused_,
                void *userdata _unused_) {

        uint8_t buf[8192];

        /* Discard broker log datagrams; nothing consumes them without journald. */
        while (recv(fd, buf, sizeof buf, MSG_DONTWAIT) >= 0)
                ;
        return 0;
}

static int manager_setup_journal_drain(Manager *m) {
        static const char path[] = JOURNAL_SOCKET_PATH;
        _cleanup_close_ int fd = -EBADF;
        sd_event_source *source = NULL;
        SocketAddress address;
        int r;

        /* dbus-broker-launch needs this endpoint even in images without journald.
         * A managed listener takes precedence, including after daemon-reload. */
        r = sockaddr_listen_parse(&address, path);
        if (r < 0)
                return r;
        address.type = SOCK_DGRAM;
        fd = sockaddr_listen_open(&address, SOCK_CLOEXEC|SOCK_NONBLOCK, 0, 0755, 0666, false);
        if (fd == -EADDRINUSE)
                return 0;
        if (fd < 0)
                return fd;
        r = sd_event_add_io(m->event, &source, fd, EPOLLIN, on_journal_drain, NULL);
        if (r < 0) {
                (void) unlink(path);
                return r;
        }
        r = sd_event_source_set_io_fd_own(source, true);
        if (r < 0) {
                sd_event_source_disable_unref(source);
                return r;
        }
        m->journal_drain = source;
        /* The event source owns the fd from here on. */
        TAKE_FD(fd);
        return 0;
}

static int on_sigterm(sd_event_source *s _unused_, const struct signalfd_siginfo *si, void *userdata) {
        Manager *m = ASSERT_PTR(userdata);

        log_info("Received SIG%s, shutting down.", signal_to_string(si->ssi_signo));
        manager_request_shutdown(m);
        return 0;
}

static int on_sigchld(
                sd_event_source *s _unused_,
                const struct signalfd_siginfo *si _unused_,
                void *userdata) {

        Manager *m = ASSERT_PTR(userdata);

        /* Reap adopted orphans. Service children are reaped by their own
         * sd_event child sources; anything left here is an orphan. */
        for (;;) {
                siginfo_t info = {};
                int r;

                info.si_pid = 0;
                r = waitid(P_ALL, 0, &info, WEXITED|WNOHANG|WNOWAIT);
                if (r < 0) {
                        if (errno == ECHILD)
                                break;
                        if (errno == EINTR)
                                continue;
                        break;
                }
                if (info.si_pid == 0)
                        break;

                /* If a unit owns this pid, let its child source handle it. */
                bool owned = false;
                for (Unit *u = m->units; u; u = u->next)
                        if ((u->main_child_source && u->main_pid == info.si_pid) ||
                            (u->child_source &&
                             (u->main_pid == info.si_pid || u->control_pid == info.si_pid ||
                              u->running_pid == info.si_pid))) {
                                owned = true;
                                break;
                        }
                if (owned)
                        break; /* sd-event will dispatch the child source */

                if (waitpid(info.si_pid, NULL, WNOHANG) <= 0)
                        break;
        }
        return 0;
}

char* find_default_target(Manager *m) {
        _cleanup_free_ char *link = NULL;

        STRV_FOREACH(dir, m->unit_paths) {
                _cleanup_free_ char *candidate = path_join(*dir, "default.target");
                if (!candidate)
                        return NULL;
                if (readlink_malloc(candidate, &link) >= 0) {
                        _cleanup_free_ char *base = NULL;
                        if (path_extract_filename(link, &base) >= 0)
                                return TAKE_PTR(base);
                        return TAKE_PTR(link);
                }
                if (access(candidate, F_OK) >= 0)
                        return strdup("default.target");
        }
        return strdup("multi-user.target");
}

int manager_run_daemon(Manager *m) {
        _cleanup_free_ char *target_name = NULL;
        _cleanup_(sd_event_source_unrefp) sd_event_source *sigterm_source = NULL, *sigint_source = NULL;
        _cleanup_(sd_event_source_unrefp) sd_event_source *sigchld_source = NULL;
        Unit *target;
        int r;

        /* One manager per runtime scope: a second instance would unlink and
         * re-bind the private/notify sockets and the listening fds, leaving
         * clients talking to whichever bound last while the other manager
         * owns the services (the "half-dead bus" after a botched restart).
         * The lock lives in the state dir and is released by the kernel when
         * the holder dies, so a crash never leaves a stale lock. */
        _cleanup_free_ char *lock_path = path_join(m->state_path, "lock");
        if (!lock_path)
                return log_oom();
        _cleanup_close_ int lock_fd = open(lock_path, O_RDWR|O_CREAT|O_CLOEXEC, 0600);
        if (lock_fd < 0)
                return log_error_errno(errno, "Failed to open manager lock %s: %m", lock_path);
        if (flock(lock_fd, LOCK_EX|LOCK_NB) < 0)
                return log_error_errno(errno, "Another manager already runs for %s: %m", m->runtime_root);

        /* Each outstanding exec may need both a child watcher and a handshake pipe.
         * Reserve room in the manager only, keeping the container hard limit intact. */
        if (getrlimit(RLIMIT_NOFILE, &m->inherited_nofile) >= 0) {
                struct rlimit limit = m->inherited_nofile;

                limit.rlim_cur = MIN(limit.rlim_max, (rlim_t) 8192);
                if (limit.rlim_cur > m->inherited_nofile.rlim_cur) {
                        if (setrlimit(RLIMIT_NOFILE, &limit) < 0)
                                log_warning_errno(errno, "Cannot raise manager file descriptor limit: %m");
                        else
                                m->raised_nofile = true;
                }
        }

        /* Obtain real exit status for daemonized descendants in non-PID1 mode. */
        if (getpid() != 1 && prctl(PR_SET_CHILD_SUBREAPER, 1) < 0)
                log_warning_errno(errno, "Cannot adopt daemonized descendants: %m");

        /* Only the daemon adopts persisted state: a separate CLI process
         * must not re-bind sockets or rewrite state files. */
        (void) manager_restore_state(m);
        (void) manager_coldplug(m);

        if (!m->user_mode) {
                r = manager_setup_machine_id();
                if (r < 0)
                        log_warning_errno(r, "Failed to initialize machine ID: %m");
        }

        /* Standalone USER images may run their own broker as PID 1. */
        if (!m->user_mode || getpid() == 1)
                (void) manager_setup_journal_drain(m);

        r = bus_context_new(m);
        if (r < 0)
                log_warning_errno(r, "Failed to set up D-Bus API: %m");

        r = manager_setup_notify(m);
        if (r < 0)
                log_warning_errno(r, "Failed to set up notify socket: %m");

        r = sd_event_add_signal(m->event, &sigterm_source, SIGTERM, on_sigterm, m);
        if (r < 0) {
                log_error_errno(r, "Failed to watch SIGTERM: %m");
                goto finish;
        }
        r = sd_event_add_signal(m->event, &sigint_source, SIGINT, on_sigterm, m);
        if (r < 0) {
                log_error_errno(r, "Failed to watch SIGINT: %m");
                goto finish;
        }
        r = sd_event_add_signal(m->event, &sigchld_source, SIGCHLD, on_sigchld, m);
        if (r < 0) {
                log_error_errno(r, "Failed to watch SIGCHLD: %m");
                goto finish;
        }
        /* Child sources must dispatch before this catch-all SIGCHLD handler,
         * otherwise WNOWAIT peeking would starve them. */
        (void) sd_event_source_set_priority(sigchld_source, SD_EVENT_PRIORITY_NORMAL + 10);

        target_name = find_default_target(m);
        if (!target_name) {
                r = log_oom();
                goto finish;
        }
        free_and_replace(m->default_target, target_name);

        target = manager_load_unit(m, m->default_target);
        if (target && target->load_state == UNIT_LOADED) {
                log_info("Starting default target %s.", m->default_target);
                m->starting = true;
                r = manager_start_unit(m, target, /* wait= */ false);
                if (r < 0)
                        log_warning_errno(r, "Failed to enqueue default target: %m");
        } else
                log_info("No default target %s found; idling.", m->default_target);

        /* Pump queued jobs and dispatch events in short slices so that
         * dependency ordering makes progress even without new events. */
        for (;;) {
                r = manager_run_pending(m);
                if (r < 0 && r != -ETIMEDOUT)
                        log_warning_errno(r, "Event processing failed: %m");
                if (m->n_jobs == 0)
                        m->starting = false;
                if (m->shutting_down && !manager_has_pending_work(m))
                        break;
                r = sd_event_run(m->event, 100 * USEC_PER_MSEC);
                if (r < 0 && r != -EINTR) {
                        log_error_errno(r, "Event loop failed: %m");
                        goto finish;
                }
        }

        r = 0;

finish:
        manager_clear_bus(m);
        return r;
}
