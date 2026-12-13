/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <linux/net.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sd-daemon.h"
#include "sd-event.h"
#include "sd-id128.h"

#include "alloc-util.h"
#include "bus-common-errors.h"
#include "chase.h"
#include "dirent-util.h"
#include "env-file.h"
#include "env-util.h"
#include "extract-word.h"
#include "fd-util.h"
#include "fileio.h"
#include "fs-util.h"
#include "glob-util.h"
#include "inotify-util.h"
#include "io-util.h"
#include "list.h"
#include "log.h"
#include "manager.h"
#include "mkdir.h"
#include "parse-util.h"
#include "path-util.h"
#include "process-util.h"
#include "set.h"
#include "signal-util.h"
#include "socket-util-lite.h"
#include "stat-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "user-util-lite.h"
#include "user-util.h"

extern char **environ;

static void unit_mark_failed(Unit *u, const char *result);
static void unit_exec_ready(Unit *u, pid_t pid);
static int request_start_closure(Unit *root);
static int unit_start_socket(Unit *u);
static bool unit_has_ordering_before(Unit *first, Unit *second);
static int unit_exec_ready_handler(sd_event_source *s, int fd, uint32_t revents, void *userdata);
static int socket_dispatch_io(sd_event_source *s, int fd, uint32_t revents, void *userdata);
static int manager_dispatch_notify_fd(sd_event_source *s, int fd, uint32_t revents, void *userdata);
static int unit_poll_handler(sd_event_source *s, uint64_t usec, void *userdata);

static int timer_arm(Unit *u);
static void timer_disarm(Unit *u);
static void timer_consume_elapsed(Unit *u);
static int path_arm(Unit *u);
static void path_disarm(Unit *u);
static void trigger_service_notify(Unit *service);

static void unit_enter_running(Unit *u);
static void unit_enter_stop_signal(Unit *u, KillOperation k, bool success);
static void unit_enter_dead(Unit *u, bool success);
static void unit_stop_settle(Unit *u, bool success);
static int unit_arm_timeout(Unit *u, usec_t timeout);
static int unit_schedule_restart(Unit *u);
static int manager_pump(Manager *m, bool wait);
static int unit_start_now(Unit *u);
static uint64_t pid_starttime(pid_t pid);
static bool pid_starttime_matches(pid_t pid, uint64_t start_ticks);

/* --- socket units ----------------------------------------------------------- */

static int socket_listen_type(const char *kind) {
        if (streq(kind, "Stream"))
                return SOCK_STREAM;
        if (streq(kind, "Datagram"))
                return SOCK_DGRAM;
        if (streq(kind, "SequentialPacket"))
                return SOCK_SEQPACKET;
        return -EOPNOTSUPP; /* ListenFIFO and friends are not supported */
}

/* After a manager crash an adopted service may still own the listening
 * queue. Match the Unix endpoint to a socket fd in that process before
 * deferring the bind. A busy path alone is not evidence of ownership. */
static bool service_holds_unix_socket(Unit *service, const char *path, int type) {
        if (!service || !service->main_pid_external || service->main_pid <= 0 || path[0] != '/')
                return false;

        _cleanup_fclose_ FILE *table = fopen("/proc/net/unix", "re");
        _cleanup_closedir_ DIR *fds = opendir(procfs_file_alloca(service->main_pid, "fd"));
        _cleanup_free_ char *line = NULL;
        size_t allocated = 0;
        if (!table || !fds)
                return false;
        while (getline(&line, &allocated, table) >= 0) {
                unsigned flags, socket_type;
                unsigned long long inode;
                int offset = 0;

                if (sscanf(line, "%*s %*x %*x %x %x %*x %llu %n", &flags, &socket_type, &inode, &offset) != 3 ||
                    socket_type != (unsigned) type || (type != SOCK_DGRAM && !(flags & __SO_ACCEPTCON)) ||
                    !streq(truncate_nl(line + offset), path))
                        continue;
                rewinddir(fds);
                FOREACH_DIRENT(de, fds, return false) {
                        struct stat st;
                        if (fstatat(dirfd(fds), de->d_name, &st, 0) >= 0 && S_ISSOCK(st.st_mode) && st.st_ino == inode)
                                return true;
                }
        }
        return false;
}

static int socket_open_fds(Unit *u, Unit *adopted) {
        int r;

        for (SocketListen *s = u->bound_before_reload ?: u->listen; s; s = s->next) {
                SocketAddress a;
                int type;

                if (s->fd >= 0)
                        continue;
                type = socket_listen_type(s->kind);
                if (type < 0) {
                        log_warning("%s: unsupported Listen%s=, ignoring.", u->name, s->kind);
                        continue;
                }
                r = sockaddr_listen_parse(&a, s->address);
                if (r < 0)
                        return log_error_errno(r, "%s: failed to parse listen address %s: %m", u->name, s->address);
                a.type = type;
                s->fd = sockaddr_listen_open(&a, SOCK_CLOEXEC|SOCK_NONBLOCK,
                                             u->backlog ?: SOMAXCONN, 0755, u->socket_mode);
                if (s->fd == -EADDRINUSE && service_holds_unix_socket(adopted, s->address, type)) {
                        u->socket_bind_deferred = true;
                        continue;
                }
                if (s->fd < 0)
                        return log_error_errno(s->fd, "%s: failed to listen on %s: %m", u->name, s->address);

                struct stat st;
                if (s->address[0] == '/' && lstat(s->address, &st) >= 0 && S_ISSOCK(st.st_mode)) {
                        s->device = st.st_dev;
                        s->inode = st.st_ino;
                }
                r = sd_event_add_io(u->manager->event, &s->source, s->fd, EPOLLIN,
                                    socket_dispatch_io, u);
                if (r < 0)
                        return r;
                /* Upstream socket_watch_fds(): bound level-triggered polling
                 * so a service that has not drained its queue yet cannot
                 * monopolize the event loop. Accept=no defaults: 15/2s. */
                (void) sd_event_source_set_ratelimit(s->source, 2 * USEC_PER_SEC,
                                                     u->accept ? 150 : 15);
        }
        return 0;
}

static bool socket_list_contains(SocketListen *list, const SocketListen *endpoint) {
        for (SocketListen *s = list; s; s = s->next)
                if (streq(s->kind, endpoint->kind) && streq(s->address, endpoint->address))
                        return true;
        return false;
}

static void socket_warn_changed_listeners(Unit *u) {
        for (SocketListen *s = u->listen; s; s = s->next)
                if (!socket_list_contains(u->bound_before_reload, s))
                        log_warning("%s: restart required to listen on %s (%s).", u->name, s->address, s->kind);
        for (SocketListen *s = u->bound_before_reload; s; s = s->next)
                if (!socket_list_contains(u->listen, s))
                        log_warning("%s: restart required to close %s (%s).", u->name, s->address, s->kind);
}

static void socket_watch_fds(Unit *u, bool enabled) {
        for (SocketListen *s = u->bound_before_reload ?: u->listen; s; s = s->next)
                if (s->source)
                        (void) sd_event_source_set_enabled(s->source,
                                                           enabled ? SD_EVENT_ON : SD_EVENT_OFF);
}

static int socket_retry(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        u->socket_retry_source = sd_event_source_disable_unref(u->socket_retry_source);
        if (u->active_state == UNIT_ACTIVE && !u->socket_triggered)
                socket_watch_fds(u, true);
        return 0;
}

static void socket_close_fds(Unit *u) {
        u->socket_retry_source = sd_event_source_disable_unref(u->socket_retry_source);
        for (SocketListen *s = u->bound_before_reload ?: u->listen; s; s = s->next) {
                s->source = sd_event_source_disable_unref(s->source);
                if (s->fd >= 0) {
                        struct stat st;
                        if (u->remove_on_stop && s->address[0] == '/' && lstat(s->address, &st) >= 0 &&
                            S_ISSOCK(st.st_mode) && st.st_dev == s->device && st.st_ino == s->inode)
                                (void) unlink(s->address);
                        s->fd = safe_close(s->fd);
                }
        }
        u->socket_bind_deferred = false;
        u->bound_before_reload = socket_listen_free(u->bound_before_reload);
}

static int socket_rebind_deferred(Unit *socket_unit) {
        if (!socket_unit->socket_bind_deferred)
                return 0;
        socket_unit->socket_bind_deferred = false;
        int r = socket_open_fds(socket_unit, NULL);
        if (r < 0) {
                socket_close_fds(socket_unit);
                unit_mark_failed(socket_unit, "resources");
        }
        return r;
}

static Unit* socket_service_unit(Unit *u) {
        /* Cleared by manager_gc_units() when the service is collected. */
        if (u->activated_service && u->activated_service->load_state == UNIT_LOADED)
                return u->activated_service;
        if (!u->socket_service)
                return NULL;
        u->activated_service = manager_load_unit(u->manager, u->socket_service);
        return u->activated_service;
}

static int socket_dispatch_io(
                sd_event_source *s _unused_,
                int fd _unused_,
                uint32_t revents _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        Unit *service;
        Job *j;

        /* A connection (or datagram) arrived: start the service if it is not
         * running yet. The listening fds stay open in the manager; the service
         * receives duplicates via LISTEN_FDS. Accept=no semantics. */
        if (u->active_state != UNIT_ACTIVE || u->stop_requested || u->deferred_stop)
                return 0;
        service = socket_service_unit(u);
        if (!service || service->load_state != UNIT_LOADED)
                return 0;
        if (service->active_state == UNIT_ACTIVE || service->start_requested ||
            service->phase != PHASE_IDLE)
                return 0;

        j = manager_enqueue_job(u->manager, service, JOB_START);
        if (!j)
                return -ENOMEM;
        manager_queue_job(u->manager, j);
        /* Mirror socket_enter_running()/socket_set_state(SOCKET_RUNNING):
         * stop watching the listening fds while the service owns the queue.
         * socket_service_notify() re-arms them once the service settles. */
        u->socket_triggered = true;
        socket_watch_fds(u, false);
        unit_set_state(u, UNIT_ACTIVE, "running");
        return 0;
}

/* Propagate service state back to its Accept=no socket units, following
 * socket_trigger_notify() in the pinned src/core/socket.c. */
static void socket_service_notify(Unit *service) {
        if (!service || service->type != UNIT_SERVICE || !service->manager)
                return;
        for (Unit *u = service->manager->units; u; u = u->next) {
                if (u->type != UNIT_SOCKET || u->active_state != UNIT_ACTIVE ||
                    (!u->socket_service || manager_get_unit(u->manager, u->socket_service) != service))
                        continue;
                if (service->active_state == UNIT_ACTIVE && service->phase == PHASE_IDLE) {
                        u->socket_triggered = true;
                        socket_watch_fds(u, false);
                        unit_set_state(u, UNIT_ACTIVE, "running");
                } else if (IN_SET(service->active_state, UNIT_INACTIVE, UNIT_FAILED) &&
                           service->phase == PHASE_IDLE && !service->start_requested) {
                        if (socket_rebind_deferred(u) < 0)
                                continue;
                        u->socket_triggered = false;
                        if ((service->start_dependency_failed || streq_ptr(service->result, "condition")) &&
                            !u->socket_retry_source) {
                                /* A queued connection remains readable after a skipped start. */
                                if (sd_event_add_time_relative(u->manager->event, &u->socket_retry_source,
                                                               CLOCK_MONOTONIC, 200 * USEC_PER_MSEC, 0,
                                                               socket_retry, u) < 0)
                                        socket_watch_fds(u, true);
                        } else if (!u->socket_retry_source)
                                socket_watch_fds(u, true);
                        unit_set_state(u, UNIT_ACTIVE, "listening");
                }
        }
}

/* Collect the listening fds a service inherits from its socket units. */
static int unit_collect_socket_fds(Unit *u, int **ret_fds, char ***ret_names, size_t *ret_n) {
        _cleanup_free_ int *fds = NULL;
        _cleanup_strv_free_ char **names = NULL;
        size_t n = 0;

        for (Unit *other = u->manager->units; other; other = other->next) {
                if (other->type != UNIT_SOCKET || other->active_state != UNIT_ACTIVE)
                        continue;
                if ((!other->socket_service || manager_get_unit(u->manager, other->socket_service) != u) &&
                    !(u->sockets_set && strv_contains(u->sockets, other->name)))
                        continue;
                int r = socket_rebind_deferred(other);
                if (r < 0)
                        return r;
                for (SocketListen *s = other->bound_before_reload ?: other->listen; s; s = s->next) {
                        if (s->fd < 0)
                                continue;
                        if (!GREEDY_REALLOC(fds, n + 1))
                                return -ENOMEM;
                        if (strv_extend(&names, other->name) < 0)
                                return -ENOMEM;
                        fds[n++] = s->fd;
                }
        }
        *ret_names = TAKE_PTR(names);
        *ret_fds = TAKE_PTR(fds);
        *ret_n = n;
        return 0;
}

void unit_set_state(Unit *u, UnitActiveState active, const char *substate) {
        bool changed = u->active_state != active || !streq_ptr(u->substate, substate);
        bool was_active = IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING);
        bool is_active = IN_SET(active, UNIT_ACTIVE, UNIT_RELOADING);
        bool was_inactive = IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED);
        bool is_inactive = IN_SET(active, UNIT_INACTIVE, UNIT_FAILED);

        if (changed)
                dual_timestamp_now(&u->state_change);
        if (was_active != is_active) {
                if (is_active)
                        u->active_enter = u->state_change;
                else
                        u->active_exit = u->state_change;
        }
        if (was_inactive != is_inactive) {
                if (is_inactive)
                        u->inactive_enter = u->state_change;
                else
                        u->inactive_exit = u->state_change;
        }
        u->active_state = active;
        if (free_and_strdup(&u->substate, substate) < 0)
                log_oom();
        if (changed && u->manager)
                (void) unit_save_state(u);
        if (changed)
                bus_unit_send_change(u);
        if (changed && !u->manager->shutting_down) {
                socket_service_notify(u);
                trigger_service_notify(u);
        }
}

void unit_set_result(Unit *u, const char *result) {
        if (free_and_strdup(&u->result, result) < 0)
                log_oom();
}

static void unit_set_status(Unit *u, const char *status) {
        if (free_and_strdup(&u->status_text, status) < 0)
                log_oom();
}

static void unit_clear_running_command(Unit *u) {
        u->running_command = NULL;
        u->executing_chain = command_free(u->executing_chain);
}

static void unit_mark_failed(Unit *u, const char *result) {
        unit_set_result(u, result);
        if (u->type == UNIT_SERVICE && IN_SET(u->phase, PHASE_CONTROL, PHASE_MAIN) &&
            u->main_pid <= 0 && u->control_pid <= 0) {
                unit_stop_settle(u, false);
                return;
        }
        u->phase = PHASE_IDLE;
        unit_clear_running_command(u);
        u->start_requested = false;
        unit_set_state(u, UNIT_FAILED, "failed");
        manager_finish_job(u->manager, u, "failed");
}

/* --- process supervision -------------------------------------------------- */

static int unit_build_environment(Unit *u, char ***ret) {
        _cleanup_strv_free_ char **env = NULL;

        STRV_FOREACH(name, u->pass_environment) {
                const char *v = secure_getenv(*name);
                if (v && strv_extendf(&env, "%s=%s", *name, v) < 0)
                        return -ENOMEM;
        }
        char **configured = strv_env_merge(env, u->manager->environment, u->environment);
        if (!configured)
                return -ENOMEM;
        strv_free(env);
        env = configured;
        STRV_FOREACH(fn, u->environment_files) {
                _cleanup_strv_free_ char **file_env = NULL;
                const char *path = *fn;
                bool optional = path[0] == '-';
                int r;

                if (optional)
                        path++;
                r = load_env_file(NULL, path, &file_env);
                if (r < 0 && !optional)
                        return log_error_errno(r, "%s: cannot read EnvironmentFile %s: %m", u->name, path);
                STRV_FOREACH(e, file_env)
                        if (strv_env_replace_strdup(&env, *e) < 0)
                                return -ENOMEM;
        }

        /* systemd.exec(5) "Environment Variables Set or Propagated by the
         * Service Manager": identity variables are generated from the passwd
         * entry of the user the process runs as (User=, else the manager's
         * euid), but the manager's own environment block takes precedence
         * over generated values (source order in systemd.exec(5)), and unit
         * Environment=/EnvironmentFile= assignments take precedence over
         * both. */
        /* /etc/passwd only: glibc getpwnam/getpwuid (also the _r variants)
         * dlopen NSS modules, which a static binary must not do; distro
         * nsswitch lists sss, whose module is absent in minimal images and
         * crashes glibc with SIGFPE. */
        _cleanup_free_ struct passwd *pw_storage = NULL;
        struct passwd *pw = NULL;
        if (u->user)
                (void) lite_getpwnam(u->user, &pw_storage);
        else
                (void) lite_getpwuid(geteuid(), &pw_storage);
        pw = pw_storage;
        if (u->user && !pw)
                log_warning("Cannot resolve passwd entry for user '%s', not setting $USER/$LOGNAME/$HOME/$SHELL.", u->user);
        if (pw) {
                /* With User= the generated identity describes the target
                 * user and wins over the manager's inherited environment;
                 * without User= the inherited value (if any) wins. */
                if ((pw->pw_name && !strv_env_get(env, "USER") &&
                     (u->user || !secure_getenv("USER")) &&
                     strv_extendf(&env, "USER=%s", pw->pw_name) < 0) ||
                    (pw->pw_name && !strv_env_get(env, "LOGNAME") &&
                     (u->user || !secure_getenv("LOGNAME")) &&
                     strv_extendf(&env, "LOGNAME=%s", pw->pw_name) < 0) ||
                    (pw->pw_dir && !strv_env_get(env, "HOME") &&
                     (u->user || !secure_getenv("HOME")) &&
                     strv_extendf(&env, "HOME=%s", pw->pw_dir) < 0) ||
                    (pw->pw_shell && !strv_env_get(env, "SHELL") &&
                     (u->user || !secure_getenv("SHELL")) &&
                     strv_extendf(&env, "SHELL=%s", pw->pw_shell) < 0))
                        return -ENOMEM;
        }
        if (u->manager->user_mode) {
                if (!strv_env_get(env, "XDG_RUNTIME_DIR")) {
                        const char *xrd = secure_getenv("XDG_RUNTIME_DIR");
                        if (xrd && strv_extendf(&env, "XDG_RUNTIME_DIR=%s", xrd) < 0)
                                return -ENOMEM;
                }
                /* The user manager's session bus address, so clients inside
                 * the service (and shells it spawns) reach the right bus. */
                if (!strv_env_get(env, "DBUS_SESSION_BUS_ADDRESS")) {
                        const char *xrd = secure_getenv("XDG_RUNTIME_DIR");
                        _cleanup_free_ char *address = NULL;
                        if (xrd) {
                                address = path_join(xrd, "bus");
                                if (!address)
                                        return -ENOMEM;
                                if (strv_extendf(&env, "DBUS_SESSION_BUS_ADDRESS=unix:path=%s", address) < 0)
                                        return -ENOMEM;
                        }
                }
        }

        /* systemd.exec(5): assignments keep $VAR literal; expansion happens
         * only on Exec* command lines (replace_env_argv at spawn). */
        if (!env) {
                env = new0(char*, 1);
                if (!env)
                        return -ENOMEM;
        }
        *ret = TAKE_PTR(env);
        return 0;
}

static int unit_child_handler(sd_event_source *s, const siginfo_t *si, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (s == u->main_child_source)
                u->main_child_source = sd_event_source_disable_unref(u->main_child_source);
        else if (s == u->child_source)
                u->child_source = sd_event_source_disable_unref(u->child_source);
        else {
                sd_event_source_disable_unref(s);
                if (si->si_pid != u->main_pid && si->si_pid != u->running_pid)
                        return 0;
        }
        unit_child_exited(u, si->si_pid, si->si_code, si->si_status);
        return 0;
}

/* --- killing -----------------------------------------------------------------
 * unit_kill_context()/unit_kill() in the pinned src/core/unit.c. Without
 * cgroups the "control-group" scope is approximated by the service's
 * process group (setsid() in unit_spawn) plus a best-effort walk of /proc
 * for descendants that left the group. Processes that both left the group
 * and were reparented away from the main process cannot be found; that is
 * the documented cgroup-only case. */

/* Is pid a (transitive) child of root? Bounded by the /proc snapshot. */
static bool pid_is_descendant(pid_t pid, pid_t root) {
        for (unsigned depth = 0; depth < 64 && pid > 1; depth++) {
                pid_t ppid = 0;
                if (get_process_ppid(pid, &ppid) < 0)
                        return false;
                if (ppid == root)
                        return true;
                pid = ppid;
        }
        return false;
}

/* Signal the whole process group of the main pid and every /proc descendant
 * of main/control, excluding the pids in `except` (already signalled) and
 * the manager itself. Returns >0 if anything was signalled. */
static int send_process_signal(pid_t pid, int sig) {
        /* KillUnit may explicitly request suspension. */
        if (IN_SET(sig, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU))
                return RET_NERRNO(kill(pid, sig));
        return kill_and_sigcont(pid, sig);
}

static int unit_kill_group(Unit *u, int sig, Set *except) {
        _cleanup_closedir_ DIR *d = NULL;
        int ret = 0;
        pid_t main_pid = u->main_pid, control_pid = u->control_pid;
        /* setsid() in the child makes the group id equal to the spawned
         * pid; remember it so orphaned members stay reachable after the
         * main process was reaped (upstream keeps the cgroup instead). */
        pid_t pgid = u->main_pgid > 0 ? u->main_pgid :
                     main_pid > 0 ? main_pid : control_pid;

        if (pgid > 0 && !u->same_pgrp) {
                /* kill(-pgid) covers children and grandchildren that stayed
                 * in the group even after their parent exited. ESRCH just
                 * means the group is already gone. */
                if (kill(-pgid, sig) >= 0)
                        ret = 1;
                if (!IN_SET(sig, SIGKILL, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU))
                        (void) kill(-pgid, SIGCONT);
        }

        d = opendir("/proc");
        if (!d)
                return ret;
        FOREACH_DIRENT(de, d, break) {
                pid_t pid;
                if (parse_pid(de->d_name, &pid) < 0 || pid <= 1 || pid == getpid_cached())
                        continue;
                if (set_contains(except, PID_TO_PTR(pid)))
                        continue;
                if (pid == main_pid || pid == control_pid)
                        continue;
                /* Same group (also when SameProcessGroup=yes kept the
                 * manager's group: only descendants count then), or a
                 * descendant that called setsid() itself. */
                bool same_group = !u->same_pgrp && pgid > 0 && getpgid(pid) == pgid;
                if (!same_group &&
                    !(main_pid > 0 && pid_is_descendant(pid, main_pid)) &&
                    !(control_pid > 0 && pid_is_descendant(pid, control_pid)))
                        continue;
                if (send_process_signal(pid, sig) >= 0)
                        ret = 1;
        }
        return ret;
}

/* unit_kill_context(): returns >0 when a process worth waiting for was
 * signalled. KILL_KILL honours SendSIGKILL=; KILL_NONE never signals. */
static int unit_kill_context(Unit *u, KillOperation k) {
        _cleanup_set_free_ Set *except = NULL;
        int sig, r, ret = 0;
        bool send_sighup;

        if (u->kill_mode == KILL_NONE)
                return 0;
        if (k == KILL_KILL && !u->send_sigkill)
                return 0;
        sig = k == KILL_KILL ? u->final_kill_signal :
              k == KILL_RESTART && u->restart_kill_signal > 0 ? u->restart_kill_signal :
              u->kill_signal;
        send_sighup = u->send_sighup && k != KILL_KILL && sig != SIGHUP;

        if (set_ensure_allocated(&except, NULL) < 0)
                return log_oom();
        for (pid_t pid = u->main_pid; pid > 0; pid = 0) {
                r = kill_and_sigcont(pid, sig);
                if (r >= 0) {
                        ret = 1;
                        if (send_sighup)
                                (void) kill(pid, SIGHUP);
                } else if (r != -ESRCH)
                        log_warning_errno(r, "%s: failed to kill main process " PID_FMT ": %m", u->name, pid);
                (void) set_put(except, PID_TO_PTR(pid));
        }
        if (u->control_pid > 0) {
                r = kill_and_sigcont(u->control_pid, sig);
                if (r >= 0) {
                        ret = 1;
                        if (send_sighup)
                                (void) kill(u->control_pid, SIGHUP);
                } else if (r != -ESRCH)
                        log_warning_errno(r, "%s: failed to kill control process " PID_FMT ": %m", u->name, u->control_pid);
                (void) set_put(except, PID_TO_PTR(u->control_pid));
        }
        /* control-group: every signal goes to the group; mixed: only the
         * final SIGKILL does (SIGTERM went to the main process only). */
        if (u->kill_mode == KILL_CONTROL_GROUP || (u->kill_mode == KILL_MIXED && k == KILL_KILL))
                if (unit_kill_group(u, sig, except) > 0)
                        ret = 1;
        return ret;
}

/* unit_kill(): explicit client-requested KillUnit. whom=main/control target
 * only that pid; all also signals the group/descendants (SI_USER path of
 * upstream unit_kill). *-fail variants fail with NoSuchProcess when nothing
 * matched. KillMode= is not consulted here (upstream). */
int unit_kill(Unit *u, KillWhom whom, int signo, sd_bus_error *error) {
        bool killed = false;
        int r;

        if (IN_SET(whom, KILL_MAIN, KILL_MAIN_FAIL) && u->main_pid <= 0)
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No main process to kill");
        if (IN_SET(whom, KILL_CONTROL, KILL_CONTROL_FAIL) && u->control_pid <= 0)
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No control process to kill");
        if (u->main_pid <= 0 && u->control_pid <= 0 && !IN_SET(whom, KILL_ALL, KILL_ALL_FAIL))
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No matching processes to kill");

        if (IN_SET(whom, KILL_CONTROL, KILL_CONTROL_FAIL, KILL_ALL, KILL_ALL_FAIL) && u->control_pid > 0) {
                r = send_process_signal(u->control_pid, signo);
                if (r >= 0)
                        killed = true;
                else if (r != -ESRCH)
                        return sd_bus_error_set_errnof(error, r, "Failed to send signal to control process " PID_FMT ": %m", u->control_pid);
        }
        if (IN_SET(whom, KILL_MAIN, KILL_MAIN_FAIL, KILL_ALL, KILL_ALL_FAIL) && u->main_pid > 0) {
                r = send_process_signal(u->main_pid, signo);
                if (r >= 0)
                        killed = true;
                else if (r != -ESRCH)
                        return sd_bus_error_set_errnof(error, r, "Failed to send signal to main process " PID_FMT ": %m", u->main_pid);
        }
        if (IN_SET(whom, KILL_ALL, KILL_ALL_FAIL)) {
                _cleanup_set_free_ Set *except = NULL;
                if (set_ensure_allocated(&except, NULL) < 0)
                        return log_oom();
                if (u->main_pid > 0)
                        (void) set_put(except, PID_TO_PTR(u->main_pid));
                if (u->control_pid > 0)
                        (void) set_put(except, PID_TO_PTR(u->control_pid));
                if (unit_kill_group(u, signo, except) > 0)
                        killed = true;
        }
        if (!killed && IN_SET(whom, KILL_MAIN_FAIL, KILL_CONTROL_FAIL, KILL_ALL_FAIL))
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No matching processes to kill");
        return 0;
}

/* running_phase still identifies ExecStop after its deadline has elapsed. */
static bool unit_in_stop_command(Unit *u) {
        return u->running_phase == PHASE_STOP && streq_ptr(u->substate, "stop");
}

static int unit_timeout_handler(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);
        pid_t pid = u->control_pid > 0 ? u->control_pid : u->main_pid;
        bool stopping = u->phase == PHASE_STOPPING || IN_SET(u->running_phase, PHASE_STOP, PHASE_STOP_POST);

        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        if (pid <= 0) {
                if (u->phase == PHASE_MAIN && u->poll_source) {
                        unit_set_result(u, "timeout");
                        unit_stop_settle(u, false);
                }
                return 0;
        }

        log_warning("%s: operation timed out in %s.", u->name, strna(u->substate));
        if (!stopping && u->running_phase == PHASE_RELOAD && u->control_pid > 0) {
                u->reload_result = "timeout";
                (void) kill(u->control_pid, SIGKILL);
                return 0;
        }
        unit_set_result(u, "timeout");
        /* ExecStop has its own deadline. Only the subsequent signal phase
         * may skip escalation when SendSIGKILL=no. */
        if (unit_in_stop_command(u)) {
                unit_enter_stop_signal(u, u->restart_after_stop ? KILL_RESTART : KILL_TERMINATE, false);
                return 0;
        }
        if (!stopping) {
                u->phase = PHASE_STOPPING;
                unit_enter_stop_signal(u, KILL_TERMINATE, false);
                return 0;
        }
        if (streq_ptr(u->substate, "stop-sigkill")) {
                unit_stop_settle(u, false);
                return 0;
        }
        if (stopping && !u->send_sigkill) {
                /* service_dispatch_timer(SERVICE_STOP_SIGTERM,
                 * SERVICE_TIMEOUT_KILL with SendSIGKILL=no): skip the final
                 * signal and finish the stop chain; surviving processes are
                 * left alone but no longer tracked. */
                unit_stop_settle(u, false);
                return 0;
        }
        /* service_enter_signal(SERVICE_STOP_SIGKILL): FinalKillSignal= to
         * main/control and, per KillMode=, to the group. SendSIGKILL=no
         * leaves the processes alone (SERVICE_TIMEOUT_KILL). */
        if (unit_kill_context(u, KILL_KILL) <= 0) {
                /* Nothing was signalled (e.g. KillMode=none): settle. */
                unit_stop_settle(u, false);
                return 0;
        }
        unit_set_state(u, UNIT_DEACTIVATING, "stop-sigkill");
        (void) unit_arm_timeout(u, u->timeout_stop_usec);
        return 0;
}

static int unit_arm_timeout(Unit *u, usec_t timeout) {
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        u->deadline = timeout > 0 ? usec_add(now(CLOCK_MONOTONIC), timeout) : USEC_INFINITY;
        (void) unit_save_state(u);
        if (timeout == 0 || timeout == USEC_INFINITY || !u->manager->event)
                return 0;
        return sd_event_add_time_relative(u->manager->event, &u->timeout_source,
                                          CLOCK_MONOTONIC, timeout, 0,
                                          unit_timeout_handler, u);
}

static void child_fail(int fd) {
        uint8_t b = 0;
        if (fd >= 0)
                (void) loop_write(fd, &b, sizeof b);
        _exit(203); /* EXIT_EXEC */
}

int unit_spawn(Unit *u, Command *command, CommandPhase phase, bool main_process) {
        _cleanup_strv_free_ char **env = NULL, **argv = NULL;
        _cleanup_free_ char *executable = NULL;
        _cleanup_free_ int *except_fds = NULL;
        _cleanup_strv_free_ char **socket_names = NULL;
        size_t n_socket_fds = 0;
        int exec_pipe[2] = EBADF_PAIR, r;
        pid_t pid;

        assert(command);
        assert(command->argv && command->argv[0]);

        bool simple_start = main_process && u->service_kind == SERVICE_SIMPLE;
        bool exec_start = main_process && u->service_kind == SERVICE_EXEC;
        bool lookup_in_child = simple_start || exec_start || command->ignore_failure;

        if (!lookup_in_child) {
                r = find_executable_full(command->path, NULL, u->exec_search_path, true, &executable, NULL);
                if (r < 0) {
                        log_error_errno(r, "%s: cannot find executable %s: %m", u->name, command->path);
                        return r;
                }
        }

        r = unit_build_environment(u, &env);
        if (r < 0)
                return r;

        if (pipe2(exec_pipe, O_CLOEXEC) < 0)
                return -errno;
        if (exec_start) {
                r = fd_nonblock(exec_pipe[0], true);
                if (r < 0) {
                        safe_close_pair(exec_pipe);
                        return r;
                }
        }

        if (main_process && phase == PHASE_START && u->type == UNIT_SERVICE) {
                r = unit_collect_socket_fds(u, &except_fds, &socket_names, &n_socket_fds);
                if (r < 0) {
                        safe_close_pair(exec_pipe);
                        return r;
                }
        }

        /* Mirror upstream exec-invoke: the child keeps only stdio, the
         * listening fds and the exec status pipe; everything else the
         * manager holds must not leak into the service. Listening fds come
         * first so FORK_PACK_FDS places them at SD_LISTEN_FDS_START; the
         * exec pipe follows and keeps CLOEXEC so its closure signals
         * execve() success to the manager. */
        if (!GREEDY_REALLOC(except_fds, n_socket_fds + 1)) {
                safe_close_pair(exec_pipe);
                return -ENOMEM;
        }
        except_fds[n_socket_fds] = exec_pipe[1];
        /* StandardInput/Output/ErrorFileDescriptor: connect the client's
         * descriptors to the child's stdio (exec-invoke setup_input/output).
         * rearrange_stdio() consumes them, so they must not be packed. */
        int stdio_fds[3] = { u->stdin_fd, u->stdout_fd, u->stderr_fd };
        bool have_stdio_fds = u->stdin_fd >= 0 || u->stdout_fd >= 0 || u->stderr_fd >= 0;
        ForkFlags fork_flags = FORK_RESET_SIGNALS|FORK_CLOSE_ALL_FDS|FORK_PACK_FDS;
        if (have_stdio_fds)
                fork_flags |= FORK_REARRANGE_STDIO;
        r = safe_fork_full(u->name, have_stdio_fds ? stdio_fds : NULL, except_fds, n_socket_fds + 1,
                           fork_flags, &pid);
        if (r < 0) {
                safe_close_pair(exec_pipe);
                return r;
        }
        if (r == 0) {
                /* Child. */
                _cleanup_strv_free_ char **merged = NULL;
                size_t n_listen = n_socket_fds;
                /* pack_fds() rewrote except_fds[] in place with the new
                 * numbers; the exec write end is not necessarily
                 * SD_LISTEN_FDS_START+n_listen if a target slot was busy. */
                int exec_write_fd = except_fds[n_listen];

                /* exec-invoke.c: unless SameProcessGroup=yes the service gets
                 * its own session/process group, so KillMode=control-group /
                 * mixed can signal the whole group with kill(-pid). */
                if (!u->same_pgrp && setsid() < 0)
                        child_fail(exec_write_fd);

                /* F_DUPFD in pack_fds() does not carry O_CLOEXEC over to the
                 * new descriptor; restore it so execve() closes the write
                 * end and the parent sees EOF (upstream exec-invoke keeps
                 * exec_fd CLOEXEC for exactly this reason). */
                if (fd_cloexec(exec_write_fd, true) < 0)
                        child_fail(exec_write_fd);

                /* exec_pipe[0] was already closed by FORK_CLOSE_ALL_FDS. */
                /* Listening fds must survive execve(); the exec pipe must not. */
                for (size_t i = 0; i < n_listen; i++) {
                        if (fd_cloexec(except_fds[i], false) < 0)
                                child_fail(exec_write_fd);
                        /* Upstream flag_fds(): passed sockets are blocking
                         * unless NonBlocking=yes (not supported here). */
                        if (fd_nonblock(except_fds[i], false) < 0)
                                child_fail(exec_write_fd);
                }

                /* Resolve credentials before chdir: WorkingDirectory=~ is
                 * the home of the user the process will run as, taken from
                 * passwd (systemd.exec(5)), never from the manager's own
                 * inherited $HOME. */
                _cleanup_free_ struct passwd *pw = NULL;
                if (u->user || u->group) {
                        gid_t gid = getgid();
                        uid_t uid = getuid();
                        if (u->group) {
                                _cleanup_free_ struct group *gr = NULL;
                                (void) lite_getgrnam(u->group, &gr);
                                if (!gr)
                                        child_fail(exec_write_fd);
                                gid = gr->gr_gid;
                        }
                        if (u->user) {
                                (void) lite_getpwnam(u->user, &pw);
                                if (!pw)
                                        child_fail(exec_write_fd);
                                uid = pw->pw_uid;
                                if (!u->group)
                                        gid = pw->pw_gid;
                        }
                        if (maybe_setgroups(0, NULL) < 0 || setgid(gid) < 0 || setuid(uid) < 0)
                                child_fail(exec_write_fd);
                }

                if (u->working_directory) {
                        const char *wd = u->working_directory;
                        if (streq(wd, "~")) {
                                if (!pw)
                                        (void) lite_getpwuid(geteuid(), &pw);
                                wd = pw && !isempty(pw->pw_dir) ? pw->pw_dir : "/";
                        }
                        if (chdir(wd) < 0 && !(u->working_directory_missing_ok && IN_SET(errno, ENOENT, EACCES)))
                                child_fail(exec_write_fd);
                }

                /* StandardError=null: discard stderr (systemd.exec(5)). */
                if (u->standard_error && streq(u->standard_error, "null")) {
                        int null_fd = open("/dev/null", O_WRONLY|O_CLOEXEC);
                        if (null_fd < 0)
                                child_fail(exec_write_fd);
                        if (dup2(null_fd, STDERR_FILENO) < 0)
                                child_fail(exec_write_fd);
                        safe_close(null_fd);
                }

                /* Merge the configured environment into the inherited one. */
                merged = strv_env_merge(environ, env);
                if (!merged)
                        child_fail(exec_write_fd);

                if (u->type == UNIT_SERVICE && (main_process || IN_SET(u->notify_access, NOTIFY_EXEC, NOTIFY_ALL))) {
                        _cleanup_free_ char *notify_path = path_join(u->manager->runtime_root, "systemd/notify");
                        if (!notify_path || strv_env_assign(&merged, "NOTIFY_SOCKET", notify_path) < 0)
                                child_fail(exec_write_fd);
                }

                if (n_listen > 0) {
                        _cleanup_free_ char *names = strv_join(socket_names, ":");
                        if (!names || strv_env_assignf(&merged, "LISTEN_PID", PID_FMT, getpid_cached()) < 0 ||
                            strv_env_assignf(&merged, "LISTEN_FDS", "%zu", n_listen) < 0 ||
                            strv_env_assign(&merged, "LISTEN_FDNAMES", names) < 0)
                                child_fail(exec_write_fd);
                }

                STRV_FOREACH(name, u->unset_environment)
                        strv_env_unset(merged, *name);

                if (lookup_in_child &&
                    find_executable_full(command->path, NULL, u->exec_search_path, true, &executable, NULL) < 0)
                        child_fail(exec_write_fd);

                if (exec_start) {
                        const uint8_t marker = 1;
                        if (loop_write(exec_write_fd, &marker, sizeof marker) < 0)
                                child_fail(exec_write_fd);
                }
                if (!command->no_env_expand &&
                    replace_env_argv(command->argv, merged, &argv, NULL, NULL) < 0)
                        child_fail(exec_write_fd);

                execve(executable, argv ?: command->argv, merged);
                child_fail(exec_write_fd);
        }

        safe_close(exec_pipe[1]);

        if (!main_process && u->main_pid > 0 && u->running_pid == u->main_pid && u->child_source) {
                /* A control command has its own watcher. Keep the main
                 * child registered even after that command has exited. */
                u->main_child_source = TAKE_PTR(u->child_source);
                u->main_exec_fd = TAKE_FD(u->exec_fd);
                u->exec_source = sd_event_source_disable_unref(u->exec_source);
        }

        command->pid = pid;
        dual_timestamp_now(&command->started);
        command->exited = (dual_timestamp) {};
        command->code = command->status = 0;
        u->running_command = command;
        u->running_phase = phase;
        u->running_pid = pid;
        if (main_process) {
                if (phase == PHASE_START)
                        u->main_ignore_failure = command->ignore_failure;
                u->main_pid = u->exec_main_pid = pid;
                u->exit_timestamp = u->exit_timestamp_monotonic = 0;
                u->exit_code = u->exit_status = 0;
                u->main_pid_external = false;
                u->main_pid_starttime = pid_starttime(pid);
                u->main_pgid = u->same_pgrp ? 0 : pid;
                u->start_timestamp = now(CLOCK_REALTIME);
                u->start_timestamp_monotonic = now(CLOCK_MONOTONIC);
                /* Type=dbus: readiness is the bus name appearing, not the
                 * exec itself; watch it from spawn so a fast owner is not
                 * missed. */
                if (phase == PHASE_START && u->service_kind == SERVICE_DBUS)
                        (void) bus_unit_watch_name(u);
        } else {
                u->control_pid = pid;
                u->control_starttime = pid_starttime(pid);
        }

        r = sd_event_add_child(u->manager->event, &u->child_source, pid, WEXITED, unit_child_handler, u);
        if (r < 0) {
                safe_close(exec_pipe[0]);
                return r;
        }
        u->exec_fd = exec_pipe[0];
        u->exec_handoff = false;
        /* For Type=exec, handle the exec handshake before a fast main
         * process's exit. Other commands retain their normal event priority. */
        if (!simple_start) {
                r = sd_event_add_io(u->manager->event, &u->exec_source, exec_pipe[0], EPOLLIN|EPOLLHUP,
                                    unit_exec_ready_handler, u);
                if (r < 0)
                        return r;
                if (exec_start) {
                        r = sd_event_source_set_priority(u->exec_source, SD_EVENT_PRIORITY_NORMAL - 1);
                        if (r < 0)
                                return r;
                }
        }
        (void) unit_save_state(u);
        return 0;
}

static int unit_exec_ready_handler(sd_event_source *s _unused_, int fd, uint32_t revents, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (u->running_pid <= 0)
                return 0;

        if (u->running_phase == PHASE_START && u->service_kind == SERVICE_EXEC) {
                /* As in upstream service_dispatch_exec_io(), EOF only
                 * confirms exec after the child announces the handoff.
                 * Setup failure or a failed execve() writes a zero byte. */
                for (;;) {
                        uint8_t marker;
                        ssize_t n = read(fd, &marker, sizeof marker);

                        if (n < 0) {
                                if (errno == EINTR)
                                        continue;
                                return errno == EAGAIN ? 0 : -errno;
                        }
                        if (n == 0)
                                break;
                        u->exec_handoff = marker != 0;
                }
                u->exec_source = sd_event_source_disable_unref(u->exec_source);
                if (u->exec_handoff)
                        unit_exec_ready(u, u->running_pid);
                return 0;
        }

        u->exec_source = sd_event_source_disable_unref(u->exec_source);
        if (!(revents & EPOLLIN))
                unit_exec_ready(u, u->running_pid);
        return 0;
}

/* Spawn the next command of a phase's chain; returns -ENODATA when exhausted. */
static int unit_spawn_next(Unit *u, CommandPhase phase) {
        Command *c;
        usec_t timeout;
        int r;

        if (u->running_command && u->running_phase == phase)
                c = u->running_command->next;
        else
                c = u->commands[phase];
        if (!c)
                return -ENODATA;

        r = unit_spawn(u, c, phase, phase == PHASE_START);
        if (r < 0)
                return r;

        /* systemd.service(5): multiple commands per Exec* setting run
         * serially; later ones are control processes, only the first is
         * the main process (upstream service_enter_start_next). */
        if (phase == PHASE_START && u->running_command != c) {
                u->control_pid = u->main_pid;
                u->main_pid = 0;
                u->main_pid_starttime = 0;
        }

        timeout = IN_SET(phase, PHASE_STOP, PHASE_STOP_POST) ? u->timeout_stop_usec : u->timeout_start_usec;
        if (timeout > 0 && timeout != USEC_INFINITY)
                (void) unit_arm_timeout(u, timeout);
        return 0;
}

static void unit_set_phase_state(Unit *u, CommandPhase phase) {
        switch (phase) {
        case PHASE_CONDITION:
                u->phase = PHASE_CONTROL;
                unit_set_state(u, UNIT_ACTIVATING, "condition");
                break;
        case PHASE_START_PRE:
                u->phase = PHASE_CONTROL;
                unit_set_state(u, UNIT_ACTIVATING, "start-pre");
                break;
        case PHASE_START:
                u->phase = PHASE_MAIN;
                unit_set_state(u, UNIT_ACTIVATING, "start");
                break;
        case PHASE_START_POST:
                u->phase = PHASE_CONTROL;
                unit_set_state(u, UNIT_ACTIVATING, "start-post");
                break;
        case PHASE_RELOAD:
                u->phase = PHASE_CONTROL;
                unit_set_state(u, UNIT_RELOADING, "reload");
                break;
        case PHASE_STOP:
                u->phase = PHASE_STOPPING;
                unit_set_state(u, UNIT_DEACTIVATING, "stop");
                break;
        case PHASE_STOP_POST:
                u->phase = PHASE_STOPPING;
                unit_set_state(u, UNIT_DEACTIVATING, "stop-post");
                break;
        default:
                break;
        }
}

static int unit_begin_phase(Unit *u, CommandPhase phase) {
        int r;

        unit_set_phase_state(u, phase);
        unit_clear_running_command(u); /* start from the head of the chain */
        r = unit_spawn_next(u, phase);
        if (r >= 0 && phase == PHASE_START && u->service_kind == SERVICE_SIMPLE)
                unit_start_post_or_running(u);
        return r;
}

static void unit_fail_start_post(Unit *u) {
        u->phase = PHASE_STOPPING;
        unit_enter_stop_signal(u, KILL_TERMINATE, false);
}

void unit_start_post_or_running(Unit *u) {
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        if (u->commands[PHASE_START_POST] && !u->stop_requested) {
                u->post_done = true;
                if (unit_begin_phase(u, PHASE_START_POST) < 0) {
                        unit_set_result(u, "resources");
                        unit_fail_start_post(u);
                }
                return;
        }
        unit_enter_running(u);
}

static bool restart_policy_matches(Unit *u, bool success) {
        bool abnormal = streq_ptr(u->result, "signal");

        switch (u->restart_policy) {
        case RESTART_NO:
                return false;
        case RESTART_ALWAYS:
                return true;
        case RESTART_ON_SUCCESS:
                return success;
        case RESTART_ON_FAILURE:
                return !success;
        case RESTART_ON_ABNORMAL:
                return abnormal || streq_ptr(u->result, "timeout");
        case RESTART_ON_ABORT:
                return abnormal;
        case RESTART_ON_WATCHDOG:
                return streq_ptr(u->result, "watchdog");
        default:
                return false;
        }
}

static int unit_restart_handler(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);
        int r;

        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        u->n_restarts++;
        u->phase = PHASE_IDLE;
        if (!u->job && !manager_enqueue_job(u->manager, u, JOB_START))
                r = -ENOMEM;
        else {
                u->job->dispatched = true;
                r = u->load_state == UNIT_LOADED ? request_start_closure(u) : -ENOENT;
        }
        if (r < 0)
                unit_mark_failed(u, "resources");
        return 0;
}

static int unit_schedule_restart(Unit *u) {
        u->deadline = usec_add(now(CLOCK_MONOTONIC), u->restart_usec);
        u->phase = PHASE_AUTO_RESTART;
        unit_set_state(u, UNIT_ACTIVATING, "auto-restart");
        return sd_event_add_time_relative(u->manager->event, &u->timeout_source, CLOCK_MONOTONIC,
                                          u->restart_usec, 0, unit_restart_handler, u);
}

static void unit_enter_running_with_result(Unit *u, const char *job_result) {
        const char *sub = "running";

        if (u->main_child_source && !u->child_source) {
                u->child_source = TAKE_PTR(u->main_child_source);
                u->exec_fd = TAKE_FD(u->main_exec_fd);
                u->running_pid = u->main_pid;
                u->running_phase = PHASE_START;
        }
        u->phase = PHASE_IDLE;
        unit_clear_running_command(u);
        u->start_requested = false;
        u->stop_requested = false;
        unit_set_result(u, "success");
        if (u->type == UNIT_TARGET)
                sub = "active";
        else if (u->type == UNIT_SOCKET)
                sub = "listening";
        else if (u->type == UNIT_SERVICE && u->service_kind == SERVICE_ONESHOT)
                sub = u->main_pid > 0 ? "running" : "exited";
        else if (u->type == UNIT_SERVICE && u->main_pid <= 0)
                sub = "exited";
        unit_set_state(u, UNIT_ACTIVE, sub);
        manager_finish_job(u->manager, u, job_result);
}

static void unit_enter_running(Unit *u) {
        unit_enter_running_with_result(u, "done");
}

/* Finish the stop chain: untrack any surviving processes (they are left
 * running) and run ExecStopPost= or settle the unit. */
static void unit_stop_settle(Unit *u, bool success) {
        u->poll_source = sd_event_source_disable_unref(u->poll_source);
        u->child_source = sd_event_source_disable_unref(u->child_source);
        u->exec_source = sd_event_source_disable_unref(u->exec_source);
        u->exec_fd = safe_close(u->exec_fd);
        u->main_child_source = sd_event_source_disable_unref(u->main_child_source);
        u->main_exec_fd = safe_close(u->main_exec_fd);
        u->main_pid = 0;
        u->main_pid_starttime = 0;
        u->control_pid = 0;
        u->running_pid = 0;
        u->main_pid_external = false;
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        /* The main process may exit before startup completes or while ExecStop
         * is still running. Sweep its remaining group once the hook is done. */
        if ((u->natural_stop || unit_in_stop_command(u) ||
             (!u->stop_requested && u->phase != PHASE_STOPPING && u->main_pgid > 0)) &&
            IN_SET(u->kill_mode, KILL_CONTROL_GROUP, KILL_MIXED)) {
                if (u->kill_mode == KILL_CONTROL_GROUP)
                        (void) unit_kill_group(u, u->kill_signal, NULL);
                if (u->send_sigkill)
                        (void) unit_kill_group(u, u->final_kill_signal, NULL);
        }
        if (u->commands[PHASE_STOP_POST] && !(u->phase == PHASE_STOPPING && u->running_phase == PHASE_STOP_POST)) {
                if (unit_begin_phase(u, PHASE_STOP_POST) >= 0)
                        return;
                unit_set_result(u, "resources");
                success = false;
        }
        unit_enter_dead(u, success);
}

/* service_enter_signal(SERVICE_STOP_SIGTERM/SIGKILL): signal per KillMode=,
 * then either wait for the processes to die (arm TimeoutStopSec) or, when
 * nothing was signalled / nothing is left to wait for, continue the stop
 * chain right away. Survivors of a skipped SIGKILL (SendSIGKILL=no,
 * KillMode=none) are untracked but left running, like upstream. */
static void unit_enter_stop_signal(Unit *u, KillOperation k, bool success) {
        int r;

        r = unit_kill_context(u, k);
        if (k != KILL_KILL && r <= 0 && u->send_sigkill)
                r = unit_kill_context(u, KILL_KILL);
        if (r > 0) {
                unit_set_state(u, UNIT_DEACTIVATING, k == KILL_KILL ? "stop-sigkill" : "stop-sigterm");
                (void) unit_arm_timeout(u, u->timeout_stop_usec);
                return;
        }
        /* Nothing worth waiting for: settle now. */
        unit_stop_settle(u, success);
}

static void unit_enter_dead(Unit *u, bool success) {
        u->poll_source = sd_event_source_disable_unref(u->poll_source);
        u->main_child_source = sd_event_source_disable_unref(u->main_child_source);
        u->main_exec_fd = safe_close(u->main_exec_fd);
        u->phase = PHASE_IDLE;
        unit_clear_running_command(u);
        u->start_requested = false;
        u->main_pid = 0;
        u->main_pid_starttime = 0;
        u->control_pid = 0;
        u->running_pid = 0;
        u->main_pid_external = false;
        /* Forget the group only once it is empty; while orphaned members
         * survive, KillUnit all must still reach them (upstream keeps the
         * cgroup until it is pruned). */
        if (u->main_pgid > 0 && kill(-u->main_pgid, 0) < 0)
                u->main_pgid = 0;

        if (u->service_kind == SERVICE_DBUS)
                bus_unit_unwatch_name(u);

        if (u->type == UNIT_SOCKET)
                socket_close_fds(u);
        if (u->type == UNIT_TIMER)
                timer_disarm(u);
        if (u->type == UNIT_PATH)
                path_disarm(u);

        bool start_after_stop = u->job && u->job->start_after_stop;
        if (u->type == UNIT_SERVICE && !u->manager->shutting_down && !start_after_stop &&
            !u->stop_requested && !streq_ptr(u->result, "condition") && restart_policy_matches(u, success)) {
                u->start_dependency_failed = !success;
                if (unit_schedule_restart(u) >= 0) {
                        manager_finish_job(u->manager, u, success ? "done" : "failed");
                        return;
                }
                unit_mark_failed(u, "resources");
                return;
        }
        u->stop_requested = false;
        if (success)
                unit_set_state(u, UNIT_INACTIVE, "dead");
        else
                unit_set_state(u, UNIT_FAILED, "failed");
        if (start_after_stop) {
                /* The exit belongs to the old activation. Complete the
                 * waiting start only after its own activation settles. */
                u->job->start_after_stop = false;
                u->job->dispatched = false;
                if (!u->manager->shutting_down) {
                        manager_queue_job(u->manager, u->job);
                        return;
                }
                manager_finish_job(u->manager, u, "canceled");
                return;
        }
        manager_finish_job(u->manager, u, success ? "done" : "failed");
        if (streq_ptr(u->result, "condition"))
                unit_resume_triggers(u);
}

/* A successfully started service still runs ExecStop when its main process
 * has already exited. Failed activation goes straight to ExecStopPost. */
static void unit_stop_after_exit(Unit *u) {
        u->natural_stop = true;
        if (u->commands[PHASE_STOP]) {
                if (unit_begin_phase(u, PHASE_STOP) >= 0)
                        return;
                if (streq_ptr(u->result, "success"))
                        unit_set_result(u, "resources");
        }
        unit_stop_settle(u, streq_ptr(u->result, "success"));
}

static void unit_finish_reload(Unit *u, const char *result) {
        u->reload_requested = false;
        u->reload_result = result;
        if (u->main_pid <= 0 && (!u->remain_after_exit || !streq_ptr(u->result, "success"))) {
                manager_finish_job(u->manager, u, "failed");
                unit_stop_after_exit(u);
        } else
                unit_enter_running_with_result(u, streq(result, "success") || (u->job && u->job->kind == JOB_START) ?
                                                "done" : "failed");
}

static int unit_start_socket(Unit *u) {
        int r = socket_open_fds(u, NULL);
        if (r < 0) {
                socket_close_fds(u);
                return r;
        }
        unit_start_post_or_running(u);
        return 0;
}

static int unit_control_done(Unit *u, CommandPhase phase, bool success, int code, int status, bool exec_failed) {
        int r;

        switch (phase) {
        case PHASE_CONDITION:
                /* systemd.service(5): ExecCondition= exit 1..254 skips the
                 * unit (condition failed, job still "done"); 255 or an
                 * abnormal exit fails the unit. */
                if (!success) {
                        if (!exec_failed && code == CLD_EXITED && status >= 1 && status <= 254) {
                                u->condition_result = false;
                                u->condition_failed = true;
                                unit_set_result(u, "condition");
                                unit_stop_settle(u, true);
                                return 0;
                        }
                        unit_stop_settle(u, false);
                        return 0;
                }
                r = unit_spawn_next(u, PHASE_CONDITION);
                if (r != -ENODATA)
                        return r < 0 ? (unit_mark_failed(u, "resources"), r) : 0;
                if (u->commands[PHASE_START_PRE])
                        r = unit_begin_phase(u, PHASE_START_PRE);
                else
                        r = unit_begin_phase(u, PHASE_START);
                if (r < 0)
                        unit_mark_failed(u, "resources");
                return 0;
        case PHASE_START_PRE:
                if (!success) {
                        unit_stop_settle(u, false);
                        return 0;
                }
                r = unit_spawn_next(u, PHASE_START_PRE);
                if (r != -ENODATA)
                        return r < 0 ? (unit_mark_failed(u, "resources"), r) : 0;
                r = u->type == UNIT_SOCKET ? unit_start_socket(u) : unit_begin_phase(u, PHASE_START);
                if (r < 0)
                        unit_mark_failed(u, "resources");
                return 0;
        case PHASE_START_POST:
                if (!success) {
                        unit_fail_start_post(u);
                        return 0;
                }
                r = unit_spawn_next(u, PHASE_START_POST);
                if (r >= 0)
                        return 0;
                if (r != -ENODATA) {
                        unit_set_result(u, "resources");
                        unit_fail_start_post(u);
                        return r;
                }
                if (u->type == UNIT_SERVICE && u->main_pid <= 0) {
                        bool main_success = streq_ptr(u->result, "success");
                        if (!main_success || !u->remain_after_exit) {
                                if (main_success)
                                        unit_stop_after_exit(u);
                                else
                                        unit_stop_settle(u, false);
                                return 0;
                        }
                }
                unit_enter_running(u);
                return 0;
        case PHASE_RELOAD:
                if (success) {
                        r = unit_spawn_next(u, phase);
                        if (r == 0)
                                return 0;
                        if (r != -ENODATA) {
                                unit_finish_reload(u, "resources");
                                return 0;
                        }
                }
                unit_finish_reload(u, success ? "success" : u->reload_result ?: "exit-code");
                return 0;
        case PHASE_STOP:
                r = success ? unit_spawn_next(u, PHASE_STOP) : -ENODATA;
                if (r >= 0)
                        return 0;
                if (r != -ENODATA)
                        unit_set_result(u, "resources");
                if (u->main_pid > 0)
                        unit_enter_stop_signal(u, u->restart_after_stop ? KILL_RESTART : KILL_TERMINATE,
                                               streq_ptr(u->result, "success"));
                else
                        unit_stop_settle(u, streq_ptr(u->result, "success"));
                return 0;
        case PHASE_STOP_POST:
                r = success ? unit_spawn_next(u, PHASE_STOP_POST) : -ENODATA;
                if (r >= 0)
                        return 0;
                if (r != -ENODATA)
                        unit_set_result(u, "resources");
                unit_enter_dead(u, STRPTR_IN_SET(u->result, "success", "condition"));
                return 0;
        default:
                unit_enter_dead(u, success);
                return 0;
        }
}

static int unit_watch_external_pid(Unit *u) {
        return sd_event_add_time_relative(u->manager->event, &u->poll_source, CLOCK_MONOTONIC,
                                          0, 1, unit_poll_handler, u);
}

static void unit_adopt_daemon(Unit *u, pid_t pid) {
        pid_t parent;

        u->main_pid = u->exec_main_pid = pid;
        u->main_pid_starttime = pid_starttime(pid);
        u->main_pid_external = true;
        u->exit_timestamp = u->exit_timestamp_monotonic = 0;
        u->exit_code = u->exit_status = 0;
        if (get_process_ppid(pid, &parent) >= 0 && parent == getpid_cached() &&
            sd_event_add_child(u->manager->event, &u->child_source, pid, WEXITED, unit_child_handler, u) >= 0) {
                u->poll_source = sd_event_source_disable_unref(u->poll_source);
                u->main_pid_external = false;
                u->running_pid = pid;
        }
        unit_start_post_or_running(u);
}

/* Without a PID file only a unique live member of the launcher's private
 * process group can be identified. Never guess among multiple candidates. */
static pid_t guess_main_pid(Unit *u) {
        _cleanup_closedir_ DIR *d = opendir("/proc");
        pid_t found = 0;

        if (!d || u->main_pgid <= 1)
                return 0;
        FOREACH_DIRENT(de, d, return 0) {
                pid_t pid;
                if (parse_pid(de->d_name, &pid) < 0 || pid <= 1 ||
                    getpgid(pid) != u->main_pgid || pid_is_alive(pid) <= 0)
                        continue;
                if (found > 0)
                        return 0;
                found = pid;
        }
        return found;
}

void unit_child_exited(Unit *u, pid_t pid, int code, int status) {
        bool main = pid == u->main_pid && !u->main_pid_external, success;
        bool separate_main = main && pid != u->running_pid;
        bool main_during_control = separate_main && u->control_pid > 0;
        CommandPhase phase = separate_main ? PHASE_START : u->running_phase;
        bool ignore_failure = main ? u->main_ignore_failure :
                              u->running_command && u->running_command->ignore_failure;
        int r;

        bool exec_failed = false;
        int *exec_fd = separate_main ? &u->main_exec_fd : &u->exec_fd;
        /* A canceled control hook may exit before a stubborn main process.
         * The stop deadline still belongs to the outstanding main process. */
        bool wait_for_main = !main && u->phase == PHASE_STOPPING && u->main_pid > 0 &&
                             !IN_SET(phase, PHASE_STOP_POST, PHASE_RELOAD) && !unit_in_stop_command(u) &&
                             u->kill_mode != KILL_NONE;
        if (!separate_main && !wait_for_main &&
            !(main && u->phase == PHASE_MAIN && u->service_kind == SERVICE_FORKING && u->pid_file))
                u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        if (!separate_main)
                u->exec_source = sd_event_source_disable_unref(u->exec_source);
        if (*exec_fd >= 0 && (separate_main || pid == u->running_pid)) {
                uint8_t markers[2];
                ssize_t n;
                do
                        n = read(*exec_fd, markers, sizeof markers);
                while (n < 0 && errno == EINTR);
                if (n > 0 && markers[n - 1] == 0) {
                        code = CLD_EXITED;
                        exec_failed = true;
                        status = 203; /* EXIT_EXEC */
                }
        }
        *exec_fd = safe_close(*exec_fd);

        /* Control hooks have their own session. Clean up background processes
         * from startup preparation and canceled or timed-out reloads. */
        if (!main && (phase == PHASE_START_PRE ||
                      (phase == PHASE_RELOAD && (u->stop_requested || streq_ptr(u->reload_result, "timeout")))) &&
            !u->same_pgrp &&
            IN_SET(u->kill_mode, KILL_CONTROL_GROUP, KILL_MIXED)) {
                if (u->kill_mode == KILL_CONTROL_GROUP)
                        (void) kill(-pid, u->kill_signal);
                if (u->send_sigkill)
                        (void) kill(-pid, u->final_kill_signal);
        }

        /* Entering running or starting a hook releases running_command.
         * Match by PID so a replacement configuration gets no stale exit. */
        Command *command = u->running_command;
        if (main && (!command || command->pid != pid))
                command = u->commands[PHASE_START];
        while (command && command->pid != pid)
                command = command->next;
        if (command) {
                dual_timestamp_now(&command->exited);
                command->code = code;
                command->status = status;
        }
        if (main) {
                u->exit_timestamp = now(CLOCK_REALTIME);
                u->exit_timestamp_monotonic = now(CLOCK_MONOTONIC);
                u->exit_code = code;
                u->exit_status = status;
        }
        success = code == CLD_EXITED && status == 0;
        /* is_clean_exit() with EXIT_CLEAN_DAEMON (vendor src/shared/
         * exit-status.c): a daemon killed by SIGHUP/SIGINT/SIGTERM/SIGPIPE
         * exited cleanly even when nobody requested the stop. Control
         * commands use EXIT_CLEAN_COMMAND: only exit status 0 is clean. */
        if (!success && main && u->service_kind != SERVICE_ONESHOT && code == CLD_KILLED &&
            IN_SET(status, SIGHUP, SIGINT, SIGTERM, SIGPIPE))
                success = true;
        /* On an explicit stop (or STOPPING=1), death by our SIGTERM/SIGKILL
         * is the expected outcome, not a failure (upstream service_sigchld_event). */
        if (!success && !IN_SET(phase, PHASE_STOP, PHASE_STOP_POST) &&
            (u->stop_requested || u->notified_stop) && !streq_ptr(u->result, "timeout") && code == CLD_KILLED &&
            (IN_SET(status, SIGTERM, SIGKILL) || status == u->kill_signal || status == u->final_kill_signal ||
             (u->restart_kill_signal > 0 && status == u->restart_kill_signal)))
                success = true;
        if (!success && status == 203 && code == CLD_EXITED)
                log_warning("%s: failed to execute command.", u->name);
        if (ignore_failure)
                success = true;
        if (streq_ptr(u->result, "timeout") && phase != PHASE_STOP_POST)
                success = false;
        if (phase == PHASE_RELOAD) {
                if (streq_ptr(u->reload_result, "timeout"))
                        success = false;
                else if (!success)
                        u->reload_result = code == CLD_EXITED ? "exit-code" : "signal";
        } else if (!success && streq_ptr(u->result, "success"))
                unit_set_result(u, code == CLD_EXITED ? "exit-code" : "signal");

        /* KillMode=mixed: SIGTERM went to the main process only; once it is
         * gone the final SIGKILL sweeps the group (service_enter_signal with
         * SERVICE_STOP_SIGKILL). control-group: reap leftovers that survived
         * the initial group SIGTERM. Done before main_pid is cleared so the
         * process group id is still known. */
        if (main && u->phase == PHASE_STOPPING && !unit_in_stop_command(u) &&
            IN_SET(u->kill_mode, KILL_MIXED, KILL_CONTROL_GROUP))
                (void) unit_kill_context(u, KILL_KILL);

        if (main) {
                u->main_pid = 0;
                u->main_pid_starttime = 0;
        } else
                u->control_pid = 0;
        if (pid == u->running_pid)
                u->running_pid = 0;
        if (main_during_control || wait_for_main)
                return;

        /* Explicit stop in progress. */
        if (u->phase == PHASE_STOPPING) {
                if (main) {
                        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
                        unit_stop_settle(u, streq_ptr(u->result, "success"));
                        return;
                }
                if (phase == PHASE_RELOAD) {
                        u->reload_requested = false;
                        if (u->commands[PHASE_STOP]) {
                                if (unit_begin_phase(u, PHASE_STOP) >= 0)
                                        return;
                                unit_set_result(u, "resources");
                        }
                        unit_enter_stop_signal(u, u->restart_after_stop ? KILL_RESTART : KILL_TERMINATE,
                                               streq_ptr(u->result, "success"));
                        return;
                }
                /* A start control command died during the stop: the
                 * start chain must not continue (upstream service_sigchld_event
                 * handles SERVICE_STOP_SIGTERM, not the old control phase).
                 * Run ExecStopPost= if present, then settle. */
                if (IN_SET(phase, PHASE_CONDITION, PHASE_START_PRE, PHASE_START,
                           PHASE_START_POST)) {
                        unit_stop_settle(u, streq_ptr(u->result, "success"));
                        return;
                }
                (void) unit_control_done(u, phase, success, code, status, exec_failed);
                return;
        }

        if (main) {
                if (u->service_kind == SERVICE_NOTIFY && u->phase == PHASE_MAIN && success) {
                        unit_set_result(u, "protocol");
                        success = false;
                }

                if (u->service_kind == SERVICE_DBUS && u->phase == PHASE_MAIN && !u->bus_name_owned && success) {
                        unit_set_result(u, "protocol");
                        success = false;
                }
                /* oneshot: run the remaining ExecStart= commands serially
                 * before ExecStartPost (upstream service_enter_start_next). */
                if (u->type == UNIT_SERVICE && u->service_kind == SERVICE_ONESHOT &&
                    phase == PHASE_START && success && !u->stop_requested) {
                        r = unit_spawn_next(u, PHASE_START);
                        if (r < 0 && r != -ENODATA) {
                                unit_mark_failed(u, "resources");
                                return;
                        }
                        if (r == 0)
                                return;
                }
                /* ExecStartPost runs after the main process exits for oneshot,
                 * and right after execve() for simple/exec (service_enter_start_post). */
                if (u->type == UNIT_SERVICE && success && u->commands[PHASE_START_POST] && !u->stop_requested &&
                    (u->service_kind == SERVICE_ONESHOT ||
                     (IN_SET(u->service_kind, SERVICE_SIMPLE, SERVICE_EXEC) && !u->post_done))) {
                        u->post_done = true;
                        r = unit_begin_phase(u, PHASE_START_POST);
                        if (r >= 0)
                                return;
                        unit_set_result(u, "resources");
                        success = false;
                }
                if (u->service_kind == SERVICE_FORKING && success && !u->pid_file && u->phase == PHASE_MAIN) {
                        pid_t child = guess_main_pid(u);
                        if (child <= 0 || unit_watch_external_pid(u) < 0) {
                                unit_set_result(u, "protocol");
                                u->natural_stop = true;
                                unit_stop_settle(u, false);
                                return;
                        }
                        unit_adopt_daemon(u, child);
                        return;
                }
                if (u->service_kind == SERVICE_FORKING && success && u->pid_file && u->phase == PHASE_MAIN) {
                        /* Keep the launcher's original deadline while the daemon writes PIDFile=. */
                        if (unit_watch_external_pid(u) < 0) {
                                unit_set_result(u, "resources");
                                unit_stop_settle(u, false);
                        }
                        return;
                }
                if (success && u->remain_after_exit) {
                        unit_enter_running(u);
                        return;
                }
                if (!u->stop_requested &&
                    (u->phase == PHASE_IDLE || (u->service_kind == SERVICE_ONESHOT && success)))
                        unit_stop_after_exit(u);
                else
                        unit_stop_settle(u, success);
                return;
        }

        (void) unit_control_done(u, phase, success, code, status, exec_failed);
}

static void unit_exec_ready(Unit *u, pid_t pid) {
        CommandPhase phase = u->running_phase;
        usec_t timeout;

        if (pid != u->running_pid)
                return;
        /* READY=1 is dispatched at a higher priority than this exec-HUP
         * source, so a notify service may already be running (or dead) by
         * the time we get here. Re-arming the start timeout then would
         * SIGKILL a healthy daemon TimeoutStartSec after a successful
         * start (distro journald/dbus-broker cold boot). */
        if (u->phase == PHASE_IDLE || (u->phase == PHASE_STOPPING && !IN_SET(phase, PHASE_STOP, PHASE_STOP_POST)))
                return;

        if (phase == PHASE_START && u->service_kind == SERVICE_EXEC) {
                if (u->phase != PHASE_MAIN)
                        return;
                unit_start_post_or_running(u);
                return;
        }
        /* notify/forking/oneshot wait for READY=1 or process exit; control
         * commands simply run to completion. */
        timeout = IN_SET(phase, PHASE_STOP, PHASE_STOP_POST) ? u->timeout_stop_usec : u->timeout_start_usec;
        if (timeout > 0 && timeout != USEC_INFINITY)
                (void) unit_arm_timeout(u, timeout);
}

static void unit_notify(Unit *u, const char *key, const char *value) {
        if (streq(key, "READY") && streq_ptr(value, "1")) {
                /* service_notify_message(): READY=1 completes the start
                 * regardless of the sender pid; NotifyAccess= already
                 * authorized it (a systemd-notify helper is not the main
                 * pid). */
                if (u->type == UNIT_SERVICE) {
                        if (u->phase == PHASE_MAIN && u->service_kind == SERVICE_NOTIFY)
                                unit_start_post_or_running(u);
                        else if (u->active_state == UNIT_RELOADING && u->phase == PHASE_IDLE)
                                unit_enter_running(u);
                }
        } else if (streq(key, "STATUS"))
                unit_set_status(u, value);
        else if (streq(key, "RELOADING") && streq_ptr(value, "1") && u->active_state == UNIT_ACTIVE)
                unit_set_state(u, UNIT_RELOADING, "reload");
        else if (streq(key, "STOPPING") && streq_ptr(value, "1")) {
                if (u->type == UNIT_SERVICE && u->active_state == UNIT_ACTIVE) {
                        /* service_enter_stop_by_notify(): the service said it
                         * is going away on its own; arm the stop timeout but
                         * do not SIGTERM it again. */
                        u->phase = PHASE_STOPPING;
                        u->notified_stop = true;
                        unit_set_state(u, UNIT_DEACTIVATING, "stop-sigterm");
                        (void) unit_arm_timeout(u, u->timeout_stop_usec);
                }
        }
        (void) unit_save_state(u);
}

/* --- notify socket ---------------------------------------------------------- */

static Unit* manager_find_unit_by_pid(Manager *m, pid_t pid) {
        for (Unit *u = m->units; u; u = u->next) {
                if (u->main_pid == pid || u->control_pid == pid || u->running_pid == pid)
                        return u;
                /* systemd-notify runs as a helper child of the main process
                 * (sh -c 'systemd-notify ...; exec daemon'). Without cgroups
                 * we attribute it via the parent chain, bounded so a stray
                 * sender cannot walk arbitrary processes into a unit. */
                pid_t p = pid;
                for (unsigned depth = 0; depth < 16 && p > 1; depth++) {
                        pid_t ppid = 0;
                        if (get_process_ppid(p, &ppid) < 0 || ppid <= 1)
                                break;
                        if (ppid == u->main_pid || ppid == u->control_pid || ppid == u->running_pid)
                                return u;
                        p = ppid;
                }
        }
        return NULL;
}

static int manager_dispatch_notify_fd(
                sd_event_source *s _unused_,
                int fd,
                uint32_t revents _unused_,
                void *userdata) {

        Manager *m = ASSERT_PTR(userdata);
        char buf[4096];
        struct iovec iovec = {
                .iov_base = buf,
                .iov_len = sizeof(buf) - 1,
        };
        /* Room for credentials plus any fds a client may attach (FDSTORE=);
         * a too-small buffer would truncate the control data and drop the
         * message. Mirrors manager_dispatch_notify_fd() in the vendored
         * src/core/manager.c. */
        CMSG_BUFFER_TYPE(CMSG_SPACE(sizeof(struct ucred)) +
                         CMSG_SPACE(sizeof(int)) +
                         CMSG_SPACE(sizeof(int) * 64)) control = {};
        struct msghdr msghdr = {
                .msg_iov = &iovec,
                .msg_iovlen = 1,
                .msg_control = &control,
                .msg_controllen = sizeof(control),
        };
        struct ucred *ucred = NULL;
        struct cmsghdr *cmsg;
        int *fd_array = NULL;
        size_t n_fds = 0;
        ssize_t n;

        n = recvmsg_safe(fd, &msghdr, MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
        if (ERRNO_IS_NEG_TRANSIENT(n))
                return 0;
        if (n == -ECHRNG) {
                log_warning("Got notify message with truncated control data, ignoring.");
                return 0;
        }
        if (n == -EXFULL) {
                log_warning("Got notify message with truncated payload, ignoring.");
                return 0;
        }
        if (n < 0)
                return log_error_errno(n, "Failed to receive notification message: %m");
        buf[n] = 0;

        CMSG_FOREACH(cmsg, &msghdr) {
                if (cmsg->cmsg_level != SOL_SOCKET)
                        continue;
                if (cmsg->cmsg_type == SCM_CREDENTIALS &&
                    cmsg->cmsg_len == CMSG_LEN(sizeof(struct ucred)))
                        ucred = CMSG_TYPED_DATA(cmsg, struct ucred);
                else if (cmsg->cmsg_type == SCM_RIGHTS) {
                        fd_array = CMSG_TYPED_DATA(cmsg, int);
                        n_fds = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                }
        }

        /* FDSTORE= is a non-goal; close any attached fds instead of leaking. */
        if (n_fds > 0)
                close_many(fd_array, n_fds);

        /* manager_process_barrier_fd() in the pinned src/core/manager.c:
         * BARRIER=1 carries one fd whose closure is the whole message.
         * systemd-notify >= 252 (AlmaLinux 9) waits for that closure before
         * exiting; keeping the fd open would time out every --ready call.
         * Closing it above already answers the barrier; drop the message. */
        for (const char *p = buf; *p;) {
                const char *e = strchr(p, '\n');
                size_t len = e ? (size_t) (e - p) : strlen(p);
                if (len == 9 && memcmp(p, "BARRIER=1", 9) == 0)
                        return 0;
                p = e ? e + 1 : p + len;
        }

        if (!ucred || ucred->pid <= 0) {
                log_warning("Received notify message without valid credentials, ignoring.");
                return 0;
        }

        /* Attribute the message to a unit by sender PID; NotifyAccess=main
         * only accepts the main process, =all accepts any tracked process. */
        for (const char *p = buf;;) {
                _cleanup_free_ char *line = NULL;
                char *eq;
                Unit *u;
                int r;

                r = extract_first_word(&p, &line, "\n", 0);
                if (r <= 0)
                        break;
                eq = strchr(line, '=');
                if (!eq)
                        continue;
                *eq++ = 0;

                u = manager_find_unit_by_pid(m, ucred->pid);
                if (!u)
                        continue;
                if (u->notify_access == NOTIFY_NONE)
                        continue;
                if (u->notify_access == NOTIFY_MAIN && ucred->pid != u->main_pid)
                        continue;
                if (u->notify_access == NOTIFY_EXEC &&
                    ucred->pid != u->main_pid && ucred->pid != u->control_pid)
                        continue;
                unit_notify(u, line, eq);
        }
        return 0;
}

int manager_setup_notify(Manager *m) {
        _cleanup_free_ char *path = NULL;
        _cleanup_close_ int fd = -EBADF;
        union sockaddr_union sa = { .un.sun_family = AF_UNIX };
        int r;

        if (m->notify_fd >= 0)
                return 0;

        path = path_join(m->runtime_root, "systemd/notify");
        if (!path)
                return -ENOMEM;
        if (strlen(path) >= sizeof(sa.un.sun_path))
                return -ENAMETOOLONG;
        strcpy(sa.un.sun_path, path);
        r = mkdir_parents(path, 0755);
        if (r < 0 && r != -EEXIST)
                return r;
        (void) sockaddr_un_unlink(&sa.un);

        fd = socket(AF_UNIX, SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK, 0);
        if (fd < 0)
                return -errno;
        if (bind(fd, &sa.sa, offsetof(struct sockaddr_un, sun_path) + strlen(sa.un.sun_path) + 1) < 0)
                return -errno;
        (void) chmod(path, 0666);
        r = setsockopt_int(fd, SOL_SOCKET, SO_PASSCRED, true);
        if (r < 0)
                return r;

        r = sd_event_add_io(m->event, &m->notify_source, fd, EPOLLIN,
                            manager_dispatch_notify_fd, m);
        if (r < 0)
                return r;
        /* Process notifications before SIGCHLD so READY=1 wins over a fast exit. */
        (void) sd_event_source_set_priority(m->notify_source, SD_EVENT_PRIORITY_NORMAL - 5);
        m->notify_fd = TAKE_FD(fd);
        return 0;
}

/* --- timer units ------------------------------------------------------------
 * Follows timer_enter_waiting() in the pinned src/core/timer.c: monotonic
 * values are based on activation/startup (OnBootSec counts from manager
 * startup in a container), OnUnitActive/InactiveSec on the trigger's
 * timestamps, OnCalendar via the vendored calendarspec parser. */

static Unit* trigger_unit(Unit *u) {
        const char *name = u->type == UNIT_TIMER ? u->timer_unit : u->path_unit;
        if (!name)
                return NULL;
        return manager_load_unit(u->manager, name);
}

static void trigger_service_notify(Unit *service) {
        if (!service || !service->manager || service->manager->shutting_down)
                return;
        for (Unit *u = service->manager->units; u; u = u->next) {
                if (!IN_SET(u->type, UNIT_TIMER, UNIT_PATH) || u->active_state != UNIT_ACTIVE)
                        continue;
                const char *name = u->type == UNIT_TIMER ? u->timer_unit : u->path_unit;
                if (!name || manager_get_unit(u->manager, name) != service)
                        continue;
                if (u->type == UNIT_TIMER && service->active_state == UNIT_ACTIVATING) {
                        for (TimerSpec *t = u->timers; t; t = t->next)
                                if (STR_IN_SET(t->kind, "OnUnitActiveSec", "OnUnitInactiveSec")) {
                                        (void) timer_arm(u);
                                        break;
                                }
                } else if (service->active_state == UNIT_ACTIVE && service->phase == PHASE_IDLE) {
                        if (u->type == UNIT_PATH) {
                                path_disarm(u);
                                unit_set_state(u, UNIT_ACTIVE, "running");
                        }
                } else if (IN_SET(service->active_state, UNIT_INACTIVE, UNIT_FAILED) &&
                           service->phase == PHASE_IDLE && !service->start_requested &&
                           !service->stop_requested) {
                        if (u->type == UNIT_TIMER) {
                                /* Other one-shot deadlines can pass while the busy
                                 * target has suspended the event sources. */
                                if (streq_ptr(u->substate, "running"))
                                        timer_consume_elapsed(u);
                                (void) timer_arm(u);
                        } else {
                                unit_set_state(u, UNIT_ACTIVE, "waiting");
                                (void) path_arm(u);
                        }
                }
        }
}

static void timer_consume_elapsed(Unit *u) {
        usec_t timestamp = now(CLOCK_MONOTONIC);
        for (TimerSpec *t = u->timers; t; t = t->next)
                if (STR_IN_SET(t->kind, "OnActiveSec", "OnBootSec", "OnStartupSec") &&
                    t->elapse > 0 && t->elapse <= timestamp)
                        t->disabled = true;
}

static void timer_trigger(Unit *u) {
        Unit *service = trigger_unit(u);
        Job *j;

        timer_consume_elapsed(u);
        if (!service || service->load_state != UNIT_LOADED) {
                timer_disarm(u);
                unit_mark_failed(u, "resources");
                return;
        }
        if (service->active_state == UNIT_ACTIVE || service->phase != PHASE_IDLE || service->start_requested) {
                timer_disarm(u);
                unit_set_state(u, UNIT_ACTIVE, "running");
                return;
        }

        u->last_trigger_real = now(CLOCK_REALTIME);
        u->last_trigger_monotonic = now(CLOCK_MONOTONIC);
        if (u->timer_stamp_path)
                (void) touch_file(u->timer_stamp_path, true, u->last_trigger_real,
                                  UID_INVALID, GID_INVALID, MODE_INVALID);
        if (service->active_state != UNIT_ACTIVE && service->phase == PHASE_IDLE && !service->start_requested) {
                j = manager_enqueue_job(u->manager, service, JOB_START);
                if (j)
                        manager_queue_job(u->manager, j);
        }
        (void) timer_arm(u);
}

static int timer_elapsed_handler(sd_event_source *s, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (s == u->timer_source_real)
                u->timer_source_real = sd_event_source_disable_unref(u->timer_source_real);
        else
                u->timer_source_monotonic = sd_event_source_disable_unref(u->timer_source_monotonic);
        if (u->active_state != UNIT_ACTIVE || u->stop_requested)
                return 0;
        timer_trigger(u);
        return 0;
}

static void timer_disarm(Unit *u) {
        u->timer_source_real = sd_event_source_disable_unref(u->timer_source_real);
        u->timer_source_monotonic = sd_event_source_disable_unref(u->timer_source_monotonic);
        u->next_elapse_real = 0;
        u->next_elapse_monotonic = 0;
}

static int timer_arm(Unit *u) {
        Manager *m = u->manager;
        usec_t now_mono = now(CLOCK_MONOTONIC), now_rt = now(CLOCK_REALTIME);
        usec_t next_mono = USEC_INFINITY, next_rt = USEC_INFINITY;
        bool waiting_for_unit = false;
        Unit *service = trigger_unit(u);
        int r;

        timer_disarm(u);

        for (TimerSpec *t = u->timers; t; t = t->next) {
                usec_t base, next;

                t->elapse = 0;
                if (t->disabled)
                        continue;
                if (t->calendar) {
                        base = u->last_trigger_real ?: now_rt;
                        r = calendar_spec_next_usec(t->calendar, base, &next);
                        if (r < 0)
                                continue;
                        if (next < now_rt)
                                next = now_rt;
                        t->elapse = next;
                        next_rt = MIN(next_rt, next);
                        continue;
                }
                if (streq(t->kind, "OnActiveSec"))
                        base = u->activated_monotonic ?: now_mono;
                else if (streq(t->kind, "OnBootSec") || streq(t->kind, "OnStartupSec"))
                        base = m->startup_monotonic;
                else if (streq(t->kind, "OnUnitActiveSec")) {
                        base = MAX(service ? service->inactive_exit.monotonic : 0, u->last_trigger_monotonic);
                        if (base == 0) {
                                waiting_for_unit = true;
                                continue;
                        }
                } else if (streq(t->kind, "OnUnitInactiveSec")) {
                        base = service ? service->inactive_enter.monotonic : 0;
                        if (!service || !IN_SET(service->active_state, UNIT_INACTIVE, UNIT_FAILED) ||
                            base <= u->last_trigger_monotonic) {
                                waiting_for_unit = true;
                                continue;
                        }
                } else
                        continue;
                next = usec_add(base, t->usec);
                if (u->last_trigger_monotonic > 0 && next < now_mono &&
                    STR_IN_SET(t->kind, "OnActiveSec", "OnBootSec", "OnStartupSec")) {
                        t->disabled = true; /* one-shot */
                        continue;
                }
                if (next < now_mono)
                        next = now_mono;
                t->elapse = next;
                next_mono = MIN(next_mono, next);
        }

        if (next_mono == USEC_INFINITY && next_rt == USEC_INFINITY) {
                /* Elapsed: RemainAfterElapse=no goes inactive, otherwise stay. */
                if (waiting_for_unit)
                        unit_set_state(u, UNIT_ACTIVE, "waiting");
                else if (!u->timer_remain_after_elapse) {
                        unit_set_state(u, UNIT_INACTIVE, "elapsed");
                        manager_finish_job(m, u, "done");
                } else
                        unit_set_state(u, UNIT_ACTIVE, "elapsed");
                return 0;
        }
        if (next_mono != USEC_INFINITY) {
                u->next_elapse_monotonic = next_mono;
                r = sd_event_add_time_relative(m->event, &u->timer_source_monotonic, CLOCK_MONOTONIC,
                                               usec_sub_unsigned(next_mono, now_mono),
                                               u->timer_accuracy_usec, timer_elapsed_handler, u);
                if (r < 0)
                        return r;
        }
        if (next_rt != USEC_INFINITY) {
                u->next_elapse_real = next_rt;
                r = sd_event_add_time_relative(m->event, &u->timer_source_real, CLOCK_REALTIME,
                                               usec_sub_unsigned(next_rt, now_rt),
                                               u->timer_accuracy_usec, timer_elapsed_handler, u);
                if (r < 0)
                        return r;
        }
        unit_set_state(u, UNIT_ACTIVE, "waiting");
        return 0;
}

static int timer_setup_persistent(Unit *u) {
        /* Mirrors timer_setup_persistent()/timer_start() in the pinned
         * src/core/timer.c: the stamp file records the last trigger across
         * manager restarts; system mode uses /var/lib/systemd/timers, user
         * mode $XDG_DATA_HOME (or ~/.local/share)/systemd/timers. */
        _cleanup_free_ char *dir = NULL;
        const char *e;

        if (!u->timer_persistent)
                return 0;

        const char *data_root = secure_getenv("SYSTEMD_LITE_DATA");
        if (data_root)
                dir = path_join(data_root, "systemd/timers");
        else if (u->manager->user_mode) {
                e = secure_getenv("XDG_DATA_HOME");
                if (e)
                        dir = path_join(e, "systemd/timers");
                else {
                        const char *h = secure_getenv("HOME") ?: "/root";
                        dir = path_join(h, ".local/share/systemd/timers");
                }
        } else
                dir = strdup("/var/lib/systemd/timers");
        if (!dir)
                return -ENOMEM;
        _cleanup_free_ char *path = NULL;
        path = strjoin(dir, "/stamp-", u->name);
        if (!path)
                return -ENOMEM;
        free_and_replace(u->timer_stamp_path, path);

        struct stat st;
        if (stat(u->timer_stamp_path, &st) >= 0) {
                usec_t ft = timespec_load(&st.st_mtim);
                if (ft < now(CLOCK_REALTIME))
                        u->last_trigger_real = MAX(u->last_trigger_real, ft);
                else
                        log_warning("%s: not using persistent file timestamp as it is in the future.", u->name);
        } else if (errno == ENOENT)
                (void) touch_file(u->timer_stamp_path, true, USEC_INFINITY,
                                  UID_INVALID, GID_INVALID, MODE_INVALID);
        return 0;
}

/* --- path units -------------------------------------------------------------
 * Mirrors path_spec_watch()/path_spec_check_good() in src/core/path.c: watch
 * every existing parent directory so a not-yet-existing path can appear. */

static uint32_t path_flags(const char *kind) {
        if (streq(kind, "PathExists") || streq(kind, "PathExistsGlob"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB;
        if (streq(kind, "PathChanged"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB|IN_CLOSE_WRITE|IN_CREATE|IN_DELETE|IN_MOVED_FROM|IN_MOVED_TO;
        if (streq(kind, "PathModified"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB|IN_CLOSE_WRITE|IN_CREATE|IN_DELETE|IN_MOVED_FROM|IN_MOVED_TO|IN_MODIFY;
        if (streq(kind, "DirectoryNotEmpty"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB|IN_CREATE|IN_MOVED_TO;
        return 0;
}

static bool path_spec_good(Unit *u _unused_, PathSpec *p, bool initial) {
        if (streq(p->kind, "PathExists"))
                return access(p->path, F_OK) >= 0;
        if (streq(p->kind, "PathExistsGlob"))
                return glob_exists(p->path) > 0;
        if (streq(p->kind, "DirectoryNotEmpty")) {
                int k = dir_is_empty_at(AT_FDCWD, p->path, /* ignore_hidden_or_backup= */ true);
                return k == 0;
        }
        if (streq(p->kind, "PathChanged") || streq(p->kind, "PathModified")) {
                bool exists = access(p->path, F_OK) >= 0;
                bool good = !initial && exists != p->previous_exists;
                p->previous_exists = exists;
                return good;
        }
        return false;
}

static void path_disarm(Unit *u) {
        u->path_source = sd_event_source_disable_unref(u->path_source);
        u->path_inotify_fd = safe_close(u->path_inotify_fd);
}

static void path_trigger(Unit *u) {
        Unit *service = trigger_unit(u);
        Job *j;

        if (!service || service->load_state != UNIT_LOADED) {
                log_warning("%s: unit to trigger %s is not loadable.", u->name, strna(u->path_unit));
                return;
        }
        if (service->active_state != UNIT_ACTIVE && service->phase == PHASE_IDLE && !service->start_requested) {
                j = manager_enqueue_job(u->manager, service, JOB_START);
                if (j)
                        manager_queue_job(u->manager, j);
        }
        path_disarm(u);
        unit_set_state(u, UNIT_ACTIVE, "running");
}

static int path_dispatch_io(sd_event_source *s _unused_, int fd, uint32_t revents _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);
        union inotify_event_buffer buffer;
        ssize_t n;
        bool triggered = false, refresh = false;

        n = read(fd, &buffer, sizeof buffer);
        if (n < 0)
                return ERRNO_IS_TRANSIENT(errno) ? 0 : -errno;

        if (u->active_state != UNIT_ACTIVE || u->stop_requested)
                return 0;

        /* Any event on the watched tree: re-evaluate the specs. PathChanged
         * also fires on create/delete inside a watched directory. */
        for (PathSpec *p = u->paths; p; p = p->next) {
                if (path_spec_good(u, p, /* initial= */ false)) {
                        triggered = true;
                        break;
                }
                if (p->target_wd < 0)
                        refresh = true;
                if (STR_IN_SET(p->kind, "PathChanged", "PathModified"))
                        FOREACH_INOTIFY_EVENT(e, buffer, (size_t) n)
                                if (e->wd == p->target_wd && (e->mask & path_flags(p->kind))) {
                                        triggered = true;
                                        break;
                                }
        }
        FOREACH_INOTIFY_EVENT(e, buffer, (size_t) n)
                if (e->mask & (IN_DELETE_SELF|IN_MOVE_SELF|IN_IGNORED))
                        refresh = true;
        if (triggered)
                path_trigger(u);
        else if (refresh)
                (void) path_arm(u); /* Keep existing edge watches across unrelated creates. */
        return 0;
}

/* When a condition or dependency skips activation there may be no state
 * transition. Reinstall edge watches without immediately retrying a true
 * level condition. A new event (or reload) can try again. */
static int path_arm_full(Unit *u, bool check_level) {
        Manager *m = u->manager;
        int r;

        path_disarm(u);

        for (PathSpec *p = u->paths; p; p = p->next)
                if (path_spec_good(u, p, /* initial= */ true) && check_level) {
                        path_trigger(u);
                        if (streq_ptr(u->substate, "running"))
                                return 0;
                        check_level = false;
                }

        u->path_inotify_fd = inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
        if (u->path_inotify_fd < 0)
                return -errno;

        for (PathSpec *p = u->paths; p; p = p->next) {
                _cleanup_free_ char *copy = strdup(p->path);
                uint32_t flags = path_flags(p->kind);

                p->target_wd = -1;
                if (!copy)
                        return -ENOMEM;
                if (flags == 0) {
                        log_warning("%s: unsupported %s=, ignoring.", u->name, p->kind);
                        continue;
                }
                if (u->path_make_directory && streq(p->kind, "DirectoryNotEmpty"))
                        (void) mkdir_p(p->path, u->path_directory_mode);
                else if (u->path_make_directory && !STR_IN_SET(p->kind, "PathExists", "PathExistsGlob"))
                        (void) mkdir_parents(p->path, u->path_directory_mode);

                /* Watch the target plus every existing ancestor. */
                for (char *slash = strchr(copy, '/'); ; slash = strchr(slash + 1, '/')) {
                        uint32_t f = slash ? IN_MOVE_SELF|IN_DELETE_SELF|IN_CREATE|IN_MOVED_TO : flags;
                        char tmp = 0;
                        if (slash) {
                                char *cut = slash + (slash == copy);
                                tmp = *cut;
                                *cut = 0;
                                if (streq(p->kind, "PathExistsGlob") && string_is_glob(copy)) {
                                        _cleanup_globfree_ glob_t matches = {};
                                        r = safe_glob(copy, GLOB_ONLYDIR|GLOB_BRACE|GLOB_NOSORT, &matches);
                                        if (r == -ENOENT)
                                                break;
                                        if (r < 0)
                                                return r;
                                        STRV_FOREACH(dir, matches.gl_pathv)
                                                if (inotify_add_watch(u->path_inotify_fd, *dir, f|IN_MASK_ADD) < 0 &&
                                                    !IN_SET(errno, ENOENT, ENOTDIR))
                                                        return -errno;
                                } else if (inotify_add_watch(u->path_inotify_fd, copy, f|IN_MASK_ADD) < 0)
                                        break;
                                *cut = tmp;
                        } else {
                                p->target_wd = inotify_add_watch(u->path_inotify_fd, copy, f|IN_MASK_ADD);
                                break;
                        }
                }
        }

        /* Close the check/watch race when several missing components appear
         * during setup and no further filesystem event follows. */
        for (PathSpec *p = u->paths; p; p = p->next)
                if (path_spec_good(u, p, false) && check_level) {
                        path_trigger(u);
                        return 0;
                }

        r = sd_event_add_io(m->event, &u->path_source, u->path_inotify_fd, EPOLLIN, path_dispatch_io, u);
        if (r < 0)
                return r;
        (void) sd_event_source_set_ratelimit(u->path_source, 2 * USEC_PER_SEC, 15);
        unit_set_state(u, UNIT_ACTIVE, "waiting");
        return 0;
}

static int path_arm(Unit *u) {
        return path_arm_full(u, true);
}

void unit_resume_triggers(Unit *u) {
        socket_service_notify(u);
        for (Unit *p = u->manager->units; p; p = p->next) {
                if (p->active_state != UNIT_ACTIVE)
                        continue;
                if (p->type == UNIT_PATH && p->path_unit &&
                    manager_get_unit(u->manager, p->path_unit) == u && !p->path_source)
                        (void) path_arm_full(p, false);
                /* A timer that elapsed during a queued start is disarmed until
                 * the target settles. Cancellation has no state transition. */
                if (p->type == UNIT_TIMER && p->timer_unit && streq_ptr(p->substate, "running") &&
                    IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED) && u->phase == PHASE_IDLE &&
                    manager_get_unit(u->manager, p->timer_unit) == u) {
                        timer_consume_elapsed(p);
                        (void) timer_arm(p);
                }
        }
}

/* --- transactions ---------------------------------------------------------- */

/* Evaluate the supported condition kinds. Trigger ("|") conditions never
 * fail the start on their own; at least one trigger must be met when any
 * trigger is present (systemd.unit(5) semantics). */
static bool unit_conditions_met(Unit *u) {
        bool has_trigger = false, trigger_met = false;

        for (UnitCondition *c = u->conditions; c; c = c->next) {
                bool met;
                if (streq(c->kind, "ConditionPathExists")) {
                        met = access(c->argument, F_OK) >= 0;
                        if (c->negate)
                                met = !met;
                } else
                        met = true; /* unsupported kinds are non-goals: treat as met */
                if (c->trigger) {
                        has_trigger = true;
                        trigger_met = trigger_met || met;
                } else if (!met)
                        return false;
        }
        return !has_trigger || trigger_met;
}

static int unit_start_now(Unit *u) {
        int r;

        if (u->load_state == UNIT_MASKED)
                return -ESHUTDOWN;
        if (u->load_state != UNIT_LOADED)
                return -ENOENT;
        if (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE)
                return 0;

        u->stop_requested = false;
        u->reload_result = NULL;
        u->restart_after_stop = false;
        u->start_requested = false;
        u->post_done = false;
        unit_set_result(u, "success");

        /* systemd.unit(5): conditions are checked at start time. An unmet
         * non-trigger condition skips the unit (job succeeds, unit stays
         * inactive); ExecCondition= runs as a control phase before
         * ExecStartPre=. */
        u->condition_failed = false;
        u->condition_result = unit_conditions_met(u);
        u->conditions_checked = true;
        if (!u->condition_result) {
                log_info("%s: starting was skipped because of an unmet condition check.", u->name);
                unit_set_result(u, "condition");
                unit_enter_dead(u, true);
                return 0;
        }

        usec_t timestamp = now(CLOCK_MONOTONIC);
        if (u->restart_window_start == 0 ||
            timestamp >= usec_add(u->restart_window_start, u->restart_interval_usec)) {
                u->restart_window_start = timestamp;
                u->n_starts = 0;
        }
        if (u->restart_burst > 0 && u->restart_interval_usec > 0 && u->n_starts >= u->restart_burst) {
                unit_mark_failed(u, "start-limit-hit");
                return 0;
        }
        u->n_starts++;

        if (u->type == UNIT_TARGET) {
                unit_enter_running(u);
                return 0;
        }
        if (u->type == UNIT_SOCKET)
                return u->commands[PHASE_START_PRE] ? unit_begin_phase(u, PHASE_START_PRE) : unit_start_socket(u);
        if (u->type == UNIT_TIMER) {
                u->activated_monotonic = now(CLOCK_MONOTONIC);
                u->last_trigger_real = 0;
                u->last_trigger_monotonic = 0;
                r = timer_setup_persistent(u);
                if (r < 0)
                        return r;
                for (TimerSpec *t = u->timers; t; t = t->next)
                        t->disabled = false;
                unit_set_state(u, UNIT_ACTIVE, "waiting");
                r = timer_arm(u);
                if (r < 0)
                        return r;
                manager_finish_job(u->manager, u, "done");
                return 0;
        }
        if (u->type == UNIT_PATH) {
                unit_set_state(u, UNIT_ACTIVE, "waiting");
                r = path_arm(u);
                if (r < 0)
                        return r;
                manager_finish_job(u->manager, u, "done");
                return 0;
        }
        for (CommandPhase phase = 0; phase < _PHASE_MAX; phase++)
                for (Command *c = u->commands[phase]; c; c = c->next) {
                        c->pid = 0;
                        c->code = c->status = 0;
                        c->started = c->exited = (dual_timestamp) {};
                }
        if (u->type == UNIT_SERVICE) {
                u->status_text = mfree(u->status_text);
                u->notified_stop = false;
                u->natural_stop = false;
                u->running_phase = PHASE_START;
                u->exec_main_pid = 0;
                u->start_timestamp = u->start_timestamp_monotonic = 0;
                u->exit_timestamp = u->exit_timestamp_monotonic = 0;
                u->exit_code = u->exit_status = 0;
                if (u->commands[PHASE_CONDITION])
                        r = unit_begin_phase(u, PHASE_CONDITION);
                else if (u->commands[PHASE_START_PRE])
                        r = unit_begin_phase(u, PHASE_START_PRE);
                else
                        r = unit_begin_phase(u, PHASE_START);
                return r;
        }
        return -EOPNOTSUPP;
}

int unit_stop_now(Unit *u) {
        if (u->type == UNIT_TIMER && u->timer_stamp_path) {
                /* timer_stop() in the pinned src/core/timer.c removes the
                 * stamp so a later start does not catch up again. */
                if (unlink(u->timer_stamp_path) < 0 && errno != ENOENT)
                        log_warning_errno(errno, "%s: failed to remove stamp file: %m", u->name);
        }
        if (IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED) &&
            u->phase == PHASE_IDLE && u->main_pid <= 0 && u->control_pid <= 0) {
                u->start_requested = false;
                /* Stop jobs on an already-settled unit are no-ops, but the
                 * job itself must still complete (e.g. a redundant
                 * `systemctl stop` after the unit already exited). */
                manager_finish_job(u->manager, u, "done");
                return 0;
        }

        u->stop_requested = true;
        u->start_requested = false;
        if (u->phase == PHASE_STOPPING)
                return 0;
        if (u->type == UNIT_SOCKET)
                socket_watch_fds(u, false);
        if (u->phase == PHASE_AUTO_RESTART) {
                u->start_dependency_failed = false;
                u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
                unit_enter_dead(u, true);
                return 0;
        }
        if (u->main_pid > 0 || u->control_pid > 0)
                u->phase = PHASE_STOPPING;
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);

        if (u->control_pid > 0) {
                /* Cancel just the reload helper. ExecStop still needs the
                 * live main process, including a coldplugged non-child. */
                if (u->running_phase == PHASE_RELOAD && u->kill_mode != KILL_NONE) {
                        (void) kill_and_sigcont(u->control_pid, SIGTERM);
                        unit_set_state(u, UNIT_DEACTIVATING, "stop");
                        (void) unit_arm_timeout(u, u->timeout_stop_usec);
                        return 0;
                }
                /* A start control command is running: an explicit stop
                 * must not wait for it (ExecStartPre= can block forever, e.g.
                 * on a hung bus client). Signal it per KillMode= and let
                 * unit_child_exited() continue the stop chain. */
                if (unit_kill_context(u, u->restart_after_stop ? KILL_RESTART : KILL_TERMINATE) > 0) {
                        unit_set_state(u, UNIT_DEACTIVATING, "stop-sigterm");
                        (void) unit_arm_timeout(u, u->timeout_stop_usec);
                        return 0;
                }
                /* Nothing was signalled (KillMode=none): fall through to the
                 * stop chain; the control command is left running. */
        }
        if (u->control_pid > 0 && u->kill_mode != KILL_NONE) {
                unit_set_state(u, UNIT_DEACTIVATING, "stop");
                return 0;
        }
        if (u->control_pid > 0) {
                unit_stop_settle(u, streq_ptr(u->result, "success"));
                return 0;
        }
        if (u->commands[PHASE_STOP] && IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING)) {
                if (unit_begin_phase(u, PHASE_STOP) >= 0)
                        return 0;
                unit_set_result(u, "resources");
        }
        if (u->main_pid > 0) {
                /* Only STOPPING=1 sets stop-sigterm outside PHASE_STOPPING;
                 * a stop we signalled ourselves is already in that phase. */
                if (streq_ptr(u->substate, "stop-sigterm") && u->phase != PHASE_STOPPING) {
                        /* STOPPING=1 already moved us to stop-sigterm; the
                         * service is expected to exit on its own. */
                        unit_set_state(u, UNIT_DEACTIVATING, "stop-sigterm");
                        (void) unit_arm_timeout(u, u->timeout_stop_usec);
                        return 0;
                }
                unit_enter_stop_signal(u, u->restart_after_stop ? KILL_RESTART : KILL_TERMINATE,
                                       streq_ptr(u->result, "success"));
        } else
                unit_stop_settle(u, streq_ptr(u->result, "success"));
        return 0;
}

static int collect_start_closure(Unit *u, Set **closure) {
        int r = set_ensure_put(closure, NULL, u);
        if (r <= 0)
                return r;

        for (Dependency *d = u->dependencies; d; d = d->next) {
                Unit *other;
                if (!IN_SET(d->kind, DEP_REQUIRES, DEP_WANTS, DEP_BINDS_TO))
                        continue;
                other = manager_load_unit(u->manager, d->name);
                if (!other || other->load_state != UNIT_LOADED) {
                        if (d->kind == DEP_REQUIRES)
                                log_warning("%s: required dependency %s is not loadable.", u->name, d->name);
                        continue;
                }
                r = collect_start_closure(other, closure);
                if (r < 0)
                        return r;
        }
        return 0;
}

static bool unit_has_ordering_before(Unit *first, Unit *second) {
        for (Dependency *d = first->dependencies; d; d = d->next)
                if (d->kind == DEP_BEFORE && manager_get_unit(first->manager, d->name) == second)
                        return true;
        for (Dependency *d = second->dependencies; d; d = d->next)
                if (d->kind == DEP_AFTER && manager_get_unit(second->manager, d->name) == first)
                        return true;
        return false;
}

/* Check the combined ordering graph before changing any pending request.
 * An already running activation no longer waits for its predecessors. */
static int visit_order(Unit *u, Set *closure, bool stopping, Set **visiting, Set **done) {
        if (set_contains(*done, u))
                return 0;
        if (stopping) {
                if (!u->deferred_stop && !set_contains(closure, u))
                        return 0;
        } else if (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE ||
                   (!u->start_requested && !set_contains(closure, u)))
                return 0;
        int r = set_ensure_put(visiting, NULL, u);
        if (r <= 0)
                return r < 0 ? r : -ELOOP;

        for (Unit *other = u->manager->units; other; other = other->next)
                if (stopping ? unit_has_ordering_before(u, other) : unit_has_ordering_before(other, u)) {
                        r = visit_order(other, closure, stopping, visiting, done);
                        if (r < 0)
                                return r;
                }
        set_remove(*visiting, u);
        return set_ensure_put(done, NULL, u);
}

static bool unit_depends_on(Unit *u, DependencyKind kind, Unit *other) {
        for (Dependency *d = u->dependencies; d; d = d->next)
                if (d->kind == kind && manager_get_unit(u->manager, d->name) == other)
                        return true;
        return false;
}

static int collect_stop_closure(Unit *u, Set **closure) {
        int r = set_ensure_put(closure, NULL, u);
        if (r <= 0)
                return r;

        for (Unit *other = u->manager->units; other; other = other->next)
                if (unit_depends_on(other, DEP_PART_OF, u)) {
                        r = collect_stop_closure(other, closure);
                        if (r < 0)
                                return r;
                }
        return 0;
}

/* PartOf determines membership, not order. Mark the entire transaction
 * before unit_stop_pending() evaluates the reverse ordering edges. */
static int schedule_stop_closure(Set *closure, Unit *restart_root) {
        _cleanup_set_free_ Set *visiting = NULL, *done = NULL;
        Unit *u;

        SET_FOREACH(u, closure) {
                int r = visit_order(u, closure, true, &visiting, &done);
                if (r < 0)
                        return log_warning_errno(r, "%s: cannot order stop transaction: %m", u->name);
        }
        SET_FOREACH(u, closure) {
                if (restart_root && u != restart_root && u->active_state == UNIT_ACTIVE) {
                        Job *j = manager_enqueue_job(u->manager, u, JOB_RESTART);
                        if (!j)
                                return -ENOMEM;
                        /* The parent transaction dispatches this restart directly.
                         * deferred_stop records any remaining ordering wait. */
                        j->dispatched = true;
                        u->restart_after_stop = true;
                }
                if (u->job && u->job->kind == JOB_START && !u->job->start_after_stop)
                        manager_finish_job(u->manager, u, "canceled");
                u->deferred_stop = true;
        }
        return 0;
}

static int request_start_closure(Unit *root) {
        _cleanup_set_free_ Set *closure = NULL, *visiting = NULL, *done = NULL;
        Unit *u;
        int r = collect_start_closure(root, &closure);
        if (r < 0)
                return r;
        SET_FOREACH(u, closure) {
                r = visit_order(u, closure, false, &visiting, &done);
                if (r < 0)
                        return log_warning_errno(r, "%s: cannot order start transaction: %m", root->name);
        }
        _cleanup_set_free_ Set *conflicts = NULL, *stopped = NULL;
        SET_FOREACH(u, closure)
                for (Unit *other = root->manager->units; other; other = other->next) {
                        if (!unit_depends_on(u, DEP_CONFLICTS, other) &&
                            !unit_depends_on(other, DEP_CONFLICTS, u))
                                continue;
                        if (set_contains(closure, other))
                                return -EDEADLK;
                        if (!IN_SET(other->active_state, UNIT_INACTIVE, UNIT_FAILED) || other->start_requested) {
                                r = set_ensure_put(&conflicts, NULL, other);
                                if (r < 0)
                                        return r;
                        }
                }
        SET_FOREACH(u, conflicts) {
                r = collect_stop_closure(u, &stopped);
                if (r < 0)
                        return r;
        }
        r = schedule_stop_closure(stopped, NULL);
        if (r < 0)
                return r;
        SET_FOREACH(u, closure)
                if (u->active_state != UNIT_ACTIVE && u->phase != PHASE_AUTO_RESTART) {
                        if (u->active_state == UNIT_DEACTIVATING) {
                                if (!manager_enqueue_job(u->manager, u, JOB_START))
                                        return -ENOMEM;
                        } else if (!u->job && u->phase == PHASE_IDLE) {
                                Job *j = manager_enqueue_job(u->manager, u, JOB_START);
                                if (!j)
                                        return -ENOMEM;
                                j->dispatched = true;
                        }
                        u->start_requested = true;
                        u->start_dependency_failed = false;
                }
        return 0;
}

int manager_apply_job(Manager *m, Unit *u, JobKind kind) {
        int r;

        if (m->shutting_down && kind != JOB_STOP)
                return -ESHUTDOWN;

        switch (kind) {
        case JOB_STOP: {
                _cleanup_set_free_ Set *visited = NULL;
                r = collect_stop_closure(u, &visited);
                if (r < 0)
                        return r;
                return schedule_stop_closure(visited, u->restart_after_stop ? u : NULL);
        }

        case JOB_RELOAD:
                if (u->active_state != UNIT_ACTIVE)
                        return -ENOEXEC;
                if (!u->commands[PHASE_RELOAD])
                        return -ENOTSUP;
                u->reload_requested = true;
                u->reload_result = NULL;
                if (unit_begin_phase(u, PHASE_RELOAD) < 0)
                        unit_finish_reload(u, "resources");
                return 0;

        case JOB_RESTART:
        case JOB_TRY_RESTART:
                /* try-restart on an inactive unit is a no-op in systemd. */
                if (kind == JOB_TRY_RESTART &&
                    !IN_SET(u->active_state, UNIT_ACTIVE, UNIT_ACTIVATING, UNIT_RELOADING)) {
                        manager_finish_job(m, u, "done");
                        return 0;
                }
                if (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE ||
                    u->main_pid > 0 || u->control_pid > 0) {
                        /* Stop first; manager_finish_job() queues the start
                         * follow-up once the unit has settled. */
                        u->restart_after_stop = true;
                        return manager_apply_job(m, u, JOB_STOP);
                }
                break; /* fall through to start */

        case JOB_START:
                if (u->active_state == UNIT_DEACTIVATING && u->job && u->job->kind == JOB_START) {
                        u->job->start_after_stop = true;
                        return 0;
                }
                break;

        default:
                return -EINVAL;
        }

        if (u->load_state == UNIT_MASKED)
                return -ESHUTDOWN;
        if (u->load_state != UNIT_LOADED)
                return -ENOENT;
        if (u->phase == PHASE_AUTO_RESTART) {
                u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
                u->phase = PHASE_IDLE;
        }

        r = request_start_closure(u);
        if (r < 0) {
                u->start_dependency_failed = true;
                unit_resume_triggers(u);
                return r;
        }

        /* An already-settled unit completes its start job immediately
         * (upstream job_install: a start on an active unit is a no-op that
         * still finishes the job); otherwise the pending job would never
         * be dispatched and the client would hang. */
        if (kind == JOB_START && u->active_state == UNIT_ACTIVE && u->phase == PHASE_IDLE) {
                u->start_requested = false;
                manager_finish_job(m, u, "done");
        }

        return manager_run_pending(m);
}

static int manager_run_transaction(Manager *m, Unit *u, JobKind kind) {
        Job *j;
        int r;

        /* Keep the result through the job GC runs in the synchronous pump. */
        j = manager_enqueue_job(m, u, kind);
        if (!j)
                return -ENOMEM;
        j->retained = true;
        r = manager_apply_job(m, u, kind);
        if (r < 0)
                manager_finish_job(m, u, "failed");
        else
                r = manager_pump(m, /* wait= */ true);
        if (r >= 0 && !streq_ptr(j->result, "done"))
                r = -EIO;
        j->retained = false;
        manager_jobs_gc(m);
        return r;
}

int manager_start_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_START);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_START);
}

int manager_stop_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_STOP);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_STOP);
}

int manager_restart_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_RESTART);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_RESTART);
}

int manager_reload_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_RELOAD);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_RELOAD);
}

static bool unit_is_busy(Unit *u) {
        return u->deferred_stop || u->start_requested || u->phase != PHASE_IDLE ||
               u->main_pid > 0 || u->control_pid > 0;
}

static bool unit_ordering_ready(Unit *u) {
        for (Unit *other = u->manager->units; other; other = other->next) {
                if (other == u || !unit_is_busy(other))
                        continue;
                if ((other->deferred_stop || other->phase == PHASE_STOPPING) && unit_has_ordering_before(u, other))
                        return false;
                if (unit_has_ordering_before(other, u) &&
                    (other->start_requested || other->deferred_stop ||
                     !IN_SET(other->active_state, UNIT_ACTIVE, UNIT_FAILED)))
                        return false;
        }
        return true;
}

static bool unit_stop_pending(Unit *u) {
        if (!u->deferred_stop)
                return false;
        for (Unit *other = u->manager->units; other; other = other->next)
                if (other != u && (other->phase == PHASE_STOPPING || other->deferred_stop) &&
                    unit_has_ordering_before(u, other))
                        return false;
        u->deferred_stop = false;
        (void) unit_stop_now(u);
        return true;
}

static bool unit_start_pending(Unit *u) {
        if (!u->start_requested || u->deferred_stop || u->load_state != UNIT_LOADED ||
            u->phase != PHASE_IDLE || u->main_pid > 0 || u->control_pid > 0 ||
            u->active_state == UNIT_ACTIVE)
                return false;

        for (Dependency *d = u->dependencies; d; d = d->next) {
                if (!IN_SET(d->kind, DEP_REQUIRES, DEP_BINDS_TO))
                        continue;
                Unit *other = manager_get_unit(u->manager, d->name);
                if (other && other->load_state == UNIT_LOADED &&
                    (!unit_has_ordering_before(other, u) || other->start_requested ||
                     (other->active_state != UNIT_FAILED && !other->start_dependency_failed)))
                        continue;

                u->start_requested = false;
                u->start_dependency_failed = true;
                manager_finish_job(u->manager, u, "dependency");
                unit_resume_triggers(u);
                return true;
        }

        if (!unit_ordering_ready(u))
                return false;
        if (unit_start_now(u) < 0)
                unit_mark_failed(u, "resources");
        return true;
}

bool manager_has_pending_work(Manager *m) {
        for (Unit *u = m->units; u; u = u->next)
                if (u->deferred_stop || u->start_requested || u->phase != PHASE_IDLE ||
                    u->control_pid > 0 ||
                    (u->main_pid > 0 && u->active_state != UNIT_ACTIVE))
                        return true;
        return false;
}

static int manager_pump(Manager *m, bool wait) {
        usec_t deadline = usec_add(now(CLOCK_MONOTONIC), 120 * USEC_PER_SEC);

        assert(!m->dispatching);

        for (;;) {
                bool progressed = false;

                manager_dispatch_jobs(m);

                for (Unit *u = m->units; u; u = u->next) {
                        progressed |= unit_stop_pending(u);
                        progressed |= unit_start_pending(u);
                }

                if (!manager_has_pending_work(m))
                        return 0;
                if (!wait && !progressed)
                        return 1; /* work left for the daemon loop */
                if (now(CLOCK_MONOTONIC) > deadline)
                        return -ETIMEDOUT;

                int r = sd_event_run(m->event, 100 * USEC_PER_MSEC);
                if (r < 0)
                        return r;
        }
}

int manager_run_pending(Manager *m) {
        /* Non-blocking slice for the daemon loop: start whatever is ready,
         * dispatch due events, return. Applying a job can mark more units
         * start_requested (Wants/Requires closure), so rescan until no unit
         * can progress; a single pass would start a service before the
         * sockets appended later in the unit list got their start job. */
        for (;;) {
                bool progressed = false;

                manager_dispatch_jobs(m);
                for (Unit *u = m->units; u; u = u->next) {
                        progressed |= unit_stop_pending(u);
                        progressed |= unit_start_pending(u);
                }
                if (!progressed)
                        break;
        }
        manager_gc_units(m);
        return 0;
}

/* --- transient unit garbage collection ------------------------------------
 * unit_may_gc()/unit_gc_sweep() in the pinned src/core/unit.c: a transient
 * unit is released once it is inactive (or failed with
 * CollectMode=inactive-or-failed), has no job, no processes, no client
 * reference, and no active unit depends on it. */

static bool unit_may_gc(Unit *u) {
        if (!u->transient || u->job || u->start_requested || u->stop_requested ||
            u->phase != PHASE_IDLE || u->main_pid > 0 || u->control_pid > 0 ||
            u->restart_after_stop)
                return false;
        /* A stopped unit is kept until something releases it explicitly
         * (CollectMode=inactive-or-failed, or the last client reference
         * going away after one was held): systemctl stop/start/restart of a
         * transient service must keep working after it settled. */
        if (!u->collect_inactive_or_failed && !u->was_referenced)
                return false;
        if (bus_unit_ref_count(u) > 0)
                return false;
        if (u->collect_inactive_or_failed) {
                if (!IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED))
                        return false;
        } else if (u->active_state != UNIT_INACTIVE)
                return false;

        for (Unit *other = u->manager->units; other; other = other->next) {
                if (other == u || (!other->job && !unit_is_busy(other) &&
                                   IN_SET(other->active_state, UNIT_INACTIVE, UNIT_FAILED)))
                        continue;
                for (Dependency *d = other->dependencies; d; d = d->next)
                        if (IN_SET(d->kind, DEP_REQUIRES, DEP_WANTS, DEP_BINDS_TO, DEP_PART_OF) &&
                            streq(d->name, u->name))
                                return false;
        }
        return true;
}

void manager_gc_units(Manager *m) {
        Unit **p = &m->units;

        while (*p) {
                Unit *u = *p;
                if (unit_may_gc(u)) {
                        *p = u->next;
                        u->next = NULL;
                        /* Sockets cache the service they trigger; the pointer
                         * must not dangle after collection. */
                        for (Unit *other = m->units; other; other = other->next)
                                if (other->activated_service == u)
                                        other->activated_service = NULL;
                        bus_unit_removed(u);
                        unit_free(u);
                } else
                        p = &u->next;
        }
}

/* manager_client_environment_modify() in the pinned src/core/manager.c. */
int manager_environment_modify(Manager *m, char **minus, char **plus) {
        _cleanup_strv_free_ char **l = NULL;

        if (strv_isempty(minus) && strv_isempty(plus))
                return 0;
        if (!strv_isempty(m->environment)) {
                l = strv_copy(m->environment);
                if (!l)
                        return -ENOMEM;
        }
        if (!strv_isempty(minus)) {
                char **a = strv_env_delete(l, 1, minus);
                if (!a)
                        return -ENOMEM;
                strv_free(l);
                l = a;
        }
        if (!strv_isempty(plus)) {
                char **b = strv_env_merge(l, plus);
                if (!b)
                        return -ENOMEM;
                strv_free(l);
                l = b;
        }
        strv_free(m->environment);
        m->environment = TAKE_PTR(l);
        return 0;
}

/* --- manager lifecycle ------------------------------------------------------ */

/* Only merge names when the resolved file is also the canonical name's
 * fragment in our search path. An external link may have a different basename. */
static char* unit_alias_target(Manager *m, const char *name) {
        bool found = false;
        STRV_FOREACH(dir, m->unit_paths) {
                _cleanup_free_ char *path = path_join(*dir, name), *resolved = NULL, *base = NULL;
                struct stat st;

                if (!path || lstat(path, &st) < 0)
                        continue;
                found = true;
                if (!S_ISLNK(st.st_mode) || chase(path, NULL, 0, &resolved, NULL) < 0 ||
                    path_extract_filename(resolved, &base) < 0 || streq(name, base) ||
                    !unit_name_is_valid(base, UNIT_NAME_ANY) ||
                    unit_name_to_type(name) != unit_name_to_type(base))
                        break;
                STRV_FOREACH(search, m->unit_paths) {
                        _cleanup_free_ char *candidate = path_join(*search, base);

                        if (!candidate || lstat(candidate, &st) < 0)
                                continue;
                        if (!path_equal(candidate, resolved))
                                return NULL;
                        if (unit_name_is_valid(base, UNIT_NAME_TEMPLATE)) {
                                _cleanup_free_ char *instance = NULL, *id = NULL;

                                if (unit_name_is_valid(name, UNIT_NAME_TEMPLATE))
                                        return TAKE_PTR(base);
                                if (unit_name_to_instance(name, &instance) != UNIT_NAME_INSTANCE ||
                                    unit_name_replace_instance(base, instance, &id) < 0)
                                        return NULL;
                                return TAKE_PTR(id);
                        }
                        return TAKE_PTR(base);
                }
                break;
        }
        if (!found && unit_name_is_valid(name, UNIT_NAME_INSTANCE)) {
                _cleanup_free_ char *template = NULL, *instance = NULL, *id = NULL;
                if (unit_name_template(name, &template) >= 0 && unit_name_to_instance(name, &instance) >= 0) {
                        _cleanup_free_ char *target = unit_alias_target(m, template);
                        if (target && unit_name_replace_instance(target, instance, &id) >= 0)
                                return TAKE_PTR(id);
                }
        }
        return NULL;
}

static Unit* manager_find_unit(Manager *m, const char *name, char **ret_target) {
        Unit *exact = NULL;
        for (Unit *u = m->units; u; u = u->next)
                if (streq(u->name, name)) {
                        exact = u;
                        break;
                }
        if (exact && (exact->transient || exact->active_state != UNIT_INACTIVE || exact->job ||
                      (exact->load_state == UNIT_LOADED && exact->fragment_path && is_symlink(exact->fragment_path) == 0)))
                return exact;
        *ret_target = unit_alias_target(m, name);
        if (!*ret_target)
                return exact;
        for (Unit *u = m->units; u; u = u->next)
                if (streq(u->name, *ret_target))
                        return u;
        return NULL;
}

Unit* manager_get_unit(Manager *m, const char *name) {
        _cleanup_free_ char *target = NULL;

        return manager_find_unit(m, name, &target);
}

Unit* manager_load_unit(Manager *m, const char *name) {
        _cleanup_free_ char *target = NULL;
        Unit *u;

        if (!unit_name_is_valid(name, UNIT_NAME_ANY))
                return NULL;
        u = manager_find_unit(m, name, &target);
        if (!u) {
                u = unit_new(m, target ?: name);
                if (!u)
                        return NULL;
        }
        /* manager_unit_cache_should_retry_load() in the pinned
         * src/core/manager.c: a unit whose fragment was missing is looked up
         * on disk again, so a unit file that appeared after the last lookup
         * can be started without daemon-reload. */
        if (u->load_state == UNIT_NOT_FOUND && !u->transient)
                u->load_state = UNIT_STUB;
        if (u->load_state == UNIT_STUB)
                (void) unit_load(u);
        return u;
}

static char** default_unit_paths(bool user_mode) {
        char **paths = NULL;
        const char *config_home = NULL;
        _cleanup_free_ char *buffer = NULL;

        if (user_mode) {
                config_home = secure_getenv("XDG_CONFIG_HOME");
                if (!config_home) {
                        buffer = path_join(secure_getenv("HOME") ?: "/root", ".config");
                        config_home = buffer;
                }
                if (!config_home ||
                    strv_extendf(&paths, "%s/systemd/user", config_home) < 0 ||
                    strv_extend(&paths, "/etc/systemd/user") < 0 ||
                    strv_extend(&paths, "/usr/lib/systemd/user") < 0)
                        return strv_free(paths);
        } else {
                if (strv_extend(&paths, "/etc/systemd/system") < 0 ||
                    strv_extend(&paths, "/run/systemd/system") < 0 ||
                    strv_extend(&paths, "/usr/lib/systemd/system") < 0)
                        return strv_free(paths);
        }
        return paths;
}

int manager_new(bool user_mode, bool test_mode, char **unit_paths, Manager **ret) {
        _cleanup_(manager_freep) Manager *m = NULL;
        int r;

        m = new0(Manager, 1);
        if (!m)
                return -ENOMEM;

        *m = (Manager) {
                .user_mode = user_mode,
                .test_mode = test_mode,
                .notify_fd = -EBADF,
                .next_job_id = 1,
                .startup_timestamp = now(CLOCK_REALTIME),
                .startup_monotonic = now(CLOCK_MONOTONIC),
        };

        if (strv_isempty(unit_paths)) {
                m->unit_paths = default_unit_paths(user_mode);
                if (!m->unit_paths)
                        return -ENOMEM;
        } else {
                m->unit_paths = strv_copy(unit_paths);
                if (!m->unit_paths)
                        return -ENOMEM;
        }

        if (user_mode) {
                const char *runtime = secure_getenv("XDG_RUNTIME_DIR");
                if (!runtime)
                        return -ENOTDIR;
                m->runtime_root = strdup(runtime);
        } else
                m->runtime_root = strdup(secure_getenv("SYSTEMD_LITE_RUNTIME") ?: "/run");
        if (!m->runtime_root)
                return -ENOMEM;

        if (user_mode) {
                struct stat st;
                if (stat(m->runtime_root, &st) < 0) {
                        if (errno != ENOENT)
                                return -errno;
                        r = mkdir_parents(m->runtime_root, 0755);
                        if (r < 0 && r != -EEXIST)
                                return r;
                        if (mkdir(m->runtime_root, 0700) < 0 && errno != EEXIST)
                                return -errno;
                } else if (!S_ISDIR(st.st_mode))
                        return -ENOTDIR;
                else if (st.st_uid != geteuid())
                        return -EPERM;
                else if (chmod(m->runtime_root, 0700) < 0)
                        return -errno;
        }

        m->state_path = path_join(m->runtime_root, "systemd-lite");
        if (!m->state_path)
                return -ENOMEM;
        if (!user_mode) {
                /* sd_booted() in every systemctl client checks for this
                 * directory; create it before the private socket appears. */
                _cleanup_free_ char *sysdir = path_join(m->runtime_root, "systemd/system");
                if (!sysdir)
                        return -ENOMEM;
                r = mkdir_parents(sysdir, 0755);
                if (r < 0 && r != -EEXIST)
                        return r;
                if (mkdir(sysdir, 0755) < 0 && errno != EEXIST)
                        return -errno;
        }
        r = mkdir_parents(m->state_path, 0755);
        if (r < 0 && r != -EEXIST)
                return r;
        if (mkdir(m->state_path, 0755) < 0 && errno != EEXIST)
                return -errno;

        r = sd_event_default(&m->event);
        if (r < 0)
                return r;

        /* sd-event requires SIGCHLD blocked before watching children. */
        r = sigprocmask_many(SIG_BLOCK, NULL, SIGCHLD, SIGTERM, SIGINT);
        if (r < 0)
                return r;

        *ret = TAKE_PTR(m);
        return 0;
}

Manager* manager_free(Manager *m) {
        if (!m)
                return NULL;

        while (m->job_queue) {
                Job *j = m->job_queue;
                LIST_REMOVE(queue, m->job_queue, j);
        }
        while (m->jobs) {
                Job *j = m->jobs;
                m->jobs = j->next;
                job_free(j);
        }
        while (m->units) {
                Unit *u = m->units;
                m->units = u->next;
                unit_free(u);
        }
        strv_free(m->unit_paths);
        strv_free(m->environment);
        free(m->runtime_root);
        free(m->state_path);
        free(m->default_target);
        sd_event_source_disable_unref(m->notify_source);
        safe_close(m->notify_fd);
        sd_event_unref(m->event);
        return mfree(m);
}

/* --- state persistence ------------------------------------------------------
 * The test-mode CLI runs each command in a fresh process, so unit state is
 * mirrored to small key=value files under <runtime>/systemd-lite/. The daemon
 * uses the same files to expose state after a manager restart. */

int unit_save_state(Unit *u) {
        Manager *m = u->manager;

        _cleanup_free_ char *fn = NULL, *content = NULL;
        int r;

        if (!m->state_path)
                return 0;

        /* Transient units live in memory only: a stale state file
         * would resurrect them as not-found stubs with old state
         * after a manager restart. */
        if (u->transient)
                return 0;
        fn = path_join(m->state_path, u->name);
        if (!fn)
                return -ENOMEM;
        /* Units that never loaded and never ran carry no state worth
         * persisting; drop any earlier file so a mere name lookup
         * (GetUnit miss, failed StopUnit) does not resurrect the unit
         * on the next manager start. */
        if (u->load_state != UNIT_LOADED && u->active_state == UNIT_INACTIVE &&
            u->main_pid <= 0 && u->control_pid <= 0) {
                if (unlink(fn) < 0 && errno != ENOENT)
                        log_warning_errno(errno, "%s: failed to remove state file: %m", u->name);
                return 0;
        }
        sd_id128_t boot;
        if (asprintf(&content,
                     "boot=%s\nactive=%s\nsub=%s\nresult=%s\nmain_pid=" PID_FMT "\n"
                     "exec_pid=" PID_FMT "\nmain_starttime=%" PRIu64 "\ndeadline=%" PRIu64 "\n"
                     "control_pid=" PID_FMT "\ncontrol_starttime=%" PRIu64 "\n"
                     "start_ts=%" PRIu64 "\nexit_ts=%" PRIu64 "\n"
                     "active_ts=%" PRIu64 "\ninactive_ts=%" PRIu64 "\n"
                     "n_restarts=%u\nstatus=%s\n",
                     sd_id128_get_boot(&boot) >= 0 ? SD_ID128_TO_STRING(boot) : "",
                     unit_active_state_to_string(u->active_state),
                     u->substate ?: "dead",
                     u->result ?: "success",
                     u->main_pid, u->exec_main_pid,
                     u->main_pid > 0 ? u->main_pid_starttime : 0, u->deadline,
                     u->control_pid, u->control_starttime,
                     u->start_timestamp, u->exit_timestamp,
                     u->active_enter.realtime, u->inactive_enter.realtime,
                     u->n_restarts,
                     u->status_text ?: "") < 0)
                return -ENOMEM;
        r = write_string_file(fn, content, WRITE_STRING_FILE_CREATE|WRITE_STRING_FILE_ATOMIC);
        if (r < 0)
                return r;
        return 0;
}

static int unit_poll_handler(sd_event_source *s, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (u->phase == PHASE_STOPPING && u->control_pid > 0 && !u->child_source) {
                if (pid_is_alive(u->control_pid) > 0 && pid_starttime_matches(u->control_pid, u->control_starttime)) {
                        (void) sd_event_source_set_time_relative(s, 50 * USEC_PER_MSEC);
                        (void) sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
                        return 0;
                }
                u->control_pid = 0;
                if (u->main_pid > 0) {
                        unit_enter_stop_signal(u, KILL_TERMINATE, true);
                        if (u->poll_source) {
                                (void) sd_event_source_set_time_relative(s, 50 * USEC_PER_MSEC);
                                (void) sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
                        }
                } else
                        unit_stop_settle(u, streq_ptr(u->result, "success"));
                return 0;
        }
        if (u->phase == PHASE_MAIN && u->main_pid <= 0) {
                _cleanup_free_ char *line = NULL;
                pid_t pid;

                if (!u->pid_file) {
                        unit_set_result(u, "protocol");
                        unit_stop_settle(u, false);
                        return 0;
                }
                if (read_one_line_file(u->pid_file, &line) >= 0 &&
                    parse_pid(line, &pid) >= 0 && pid > 1 && pid != getpid_cached() && pid_is_alive(pid) > 0) {
                        unit_adopt_daemon(u, pid);
                        if (!u->poll_source)
                                return 0;
                }
                (void) sd_event_source_set_time_relative(s, 50 * USEC_PER_MSEC);
                (void) sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
                return 0;
        }
        if (u->main_pid <= 0 || !u->main_pid_external)
                return 0;
        if (pid_is_alive(u->main_pid) > 0 && pid_starttime_matches(u->main_pid, u->main_pid_starttime)) {
                (void) sd_event_source_set_time_relative(s, 200 * USEC_PER_MSEC);
                (void) sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
                return 0;
        }
        u->poll_source = sd_event_source_disable_unref(u->poll_source);
        u->exit_timestamp = now(CLOCK_REALTIME);
        u->exit_timestamp_monotonic = now(CLOCK_MONOTONIC);
        /* The exit status of a non-child cannot be recovered after reaping. */
        u->exit_code = 0;
        u->exit_status = 0;
        if (u->phase == PHASE_MAIN)
                unit_set_result(u, "protocol");
        else if (!u->stop_requested && !u->notified_stop && u->restart_policy == RESTART_ON_FAILURE)
                unit_set_result(u, "resources");
        u->main_pid = 0;
        u->main_pid_starttime = 0;
        u->main_pid_external = false;
        /* A concurrent control command owns its timeout and finishes the phase. */
        if (u->control_pid > 0)
                return 0;
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        if (u->phase == PHASE_STOPPING)
                unit_stop_settle(u, streq_ptr(u->result, "success"));
        else if (u->phase == PHASE_IDLE && (!u->remain_after_exit || !streq_ptr(u->result, "success")))
                unit_stop_after_exit(u);
        else if (u->remain_after_exit && streq_ptr(u->result, "success"))
                unit_enter_running(u);
        else
                unit_stop_settle(u, streq_ptr(u->result, "success"));
        return 0;
}

/* A completed oneshot has no PID to validate. Only trust its active
 * state across a manager restart within the same boot. */
static void unit_deserialize_state(Unit *u, const char *content) {
        pid_t saved_pid = 0;
        sd_id128_t boot;
        bool same_boot = false;

        /* First pass: the starttime must be known before the pid can be
         * validated, regardless of the line order in the file. */
        for (const char *p = content;;) {
                _cleanup_free_ char *line = NULL;
                char *eq;
                int r;

                r = extract_first_word(&p, &line, "\n", 0);
                if (r <= 0)
                        break;
                eq = strchr(line, '=');
                if (!eq)
                        continue;
                *eq++ = 0;
                if (streq(line, "boot"))
                        same_boot = sd_id128_get_boot(&boot) >= 0 && streq(eq, SD_ID128_TO_STRING(boot));
                else if (streq(line, "main_starttime"))
                        (void) safe_atou64(eq, &u->main_pid_starttime);
                else if (streq(line, "control_pid"))
                        (void) parse_pid(eq, &u->control_pid);
                else if (streq(line, "control_starttime"))
                        (void) safe_atou64(eq, &u->control_starttime);
                else if (streq(line, "deadline"))
                        (void) safe_atou64(eq, &u->deadline);
                else if (streq(line, "exec_pid"))
                        (void) parse_pid(eq, &u->exec_main_pid);
                else if (streq(line, "main_pid"))
                        (void) parse_pid(eq, &saved_pid);
        }
        for (const char *p = content;;) {
                _cleanup_free_ char *line = NULL;
                char *eq;
                int r;

                r = extract_first_word(&p, &line, "\n", 0);
                if (r <= 0)
                        break;
                eq = strchr(line, '=');
                if (!eq)
                        continue;
                *eq++ = 0;
                if (streq(line, "active")) {
                        UnitActiveState st = unit_active_state_from_string(eq);
                        if (st >= 0)
                                u->active_state = st;
                } else if (streq(line, "sub"))
                        (void) free_and_strdup(&u->substate, eq);
                else if (streq(line, "result"))
                        (void) free_and_strdup(&u->result, eq);
                else if (streq(line, "main_pid")) {
                        if (saved_pid > 0 && kill(saved_pid, 0) >= 0 &&
                            pid_starttime_matches(saved_pid, u->main_pid_starttime)) {
                                u->main_pid = u->exec_main_pid = saved_pid;
                                u->main_pid_external = true;
                        }
                } else if (streq(line, "start_ts"))
                        (void) safe_atou64(eq, &u->start_timestamp);
                else if (streq(line, "exit_ts"))
                        (void) safe_atou64(eq, &u->exit_timestamp);
                else if (streq(line, "active_ts"))
                        (void) safe_atou64(eq, &u->active_enter.realtime);
                else if (streq(line, "inactive_ts"))
                        (void) safe_atou64(eq, &u->inactive_enter.realtime);
                else if (streq(line, "n_restarts"))
                        (void) safe_atou(eq, &u->n_restarts);
                else if (streq(line, "status") && !isempty(eq))
                        (void) free_and_strdup(&u->status_text, eq);
        }
        if (!same_boot && streq_ptr(u->substate, "exited") && u->main_pid <= 0) {
                u->active_state = UNIT_INACTIVE;
                (void) free_and_strdup(&u->substate, "dead");
        }
}

/* A pid alone does not identify a process: after a crash (or a container
 * restart with a persisted /run) an unrelated process may occupy the recorded
 * pid, and kill(pid, 0) then "confirms" a service that is really dead.
 * /proc/<pid>/stat field 22 (starttime, clock ticks since boot) identifies the
 * process instance; record it at spawn and compare on restore. */
static uint64_t pid_starttime(pid_t pid) {
        _cleanup_free_ char *content = NULL;
        char path[DECIMAL_STR_MAX(pid_t) + 32];

        snprintf(path, sizeof path, "/proc/" PID_FMT "/stat", pid);
        if (read_full_file(path, &content, NULL) < 0)
                return 0;
        char *t = strrchr(content, ')'); /* comm may contain spaces */
        if (!t)
                return 0;
        t += 2; /* skip ") " -> field 3 (state) */
        for (int field = 3; field < 22; field++) {
                t = strchr(t, ' ');
                if (!t)
                        return 0;
                t++;
        }
        uint64_t ticks = 0;
        char *end = strchr(t, ' ');
        if (end)
                *end = 0;
        if (safe_atou64(t, &ticks) < 0)
                return 0;
        return ticks;
}

static bool pid_starttime_matches(pid_t pid, uint64_t start_ticks) {
        if (start_ticks == 0)
                return true; /* state written before starttime tracking */
        uint64_t now_ticks = pid_starttime(pid);
        return now_ticks > 0 && now_ticks == start_ticks;
}

int manager_restore_state(Manager *m) {
        _cleanup_closedir_ DIR *d = NULL;

        d = opendir(m->state_path);
        if (!d)
                return errno == ENOENT ? 0 : -errno;

        FOREACH_DIRENT(de, d, return -errno) {
                _cleanup_free_ char *fn = NULL, *content = NULL;
                Unit *u;

                if (!unit_name_is_valid(de->d_name, UNIT_NAME_PLAIN|UNIT_NAME_INSTANCE))
                        continue;
                fn = path_join(m->state_path, de->d_name);
                if (!fn)
                        return -ENOMEM;
                if (read_full_file(fn, &content, NULL) < 0)
                        continue;

                u = manager_load_unit(m, de->d_name);
                if (!u)
                        continue;

                unit_deserialize_state(u, content);

                if (u->main_pid > 0 && u->main_pid_external && !u->poll_source)
                        (void) unit_watch_external_pid(u);
        }
        return 0;
}

/* manager_coldplug() in the pinned src/core/manager.c: persisted state alone
 * must never make a unit active. After a manager restart the listening fds,
 * event sources and children are gone; a socket left "active (listening)"
 * with no fds accepts connections into a dead backlog and its service is
 * never activated (LISTEN_FDS never handed out). Re-establish the runtime for
 * every restored unit, or reset it so the normal start path runs again. */
int manager_coldplug(Manager *m) {
        for (Unit *u = m->units; u; u = u->next) {
                if (u->load_state != UNIT_LOADED && !(u->type == UNIT_SERVICE && u->main_pid > 0)) {
                        u->control_pid = 0;
                        u->active_state = UNIT_INACTIVE;
                        (void) free_and_strdup(&u->substate, "dead");
                        u->main_pid = 0;
                        u->main_pid_starttime = 0;
                        continue;
                }
                switch (u->type) {
                case UNIT_SOCKET: {
                        if (u->active_state != UNIT_ACTIVE)
                                break;
                        int r = socket_open_fds(u, manager_get_unit(m, u->socket_service ?: ""));
                        if (r < 0) {
                                log_warning_errno(r, "%s: failed to re-bind listening sockets, resetting: %m", u->name);
                                socket_close_fds(u);
                                u->active_state = UNIT_INACTIVE;
                                (void) free_and_strdup(&u->substate, "dead");
                        } else {
                                /* Whether the service still owns the queue is
                                 * decided by socket_service_notify() once the
                                 * service state is validated below. */
                                u->socket_triggered = false;
                                socket_watch_fds(u, true);
                                u->active_state = UNIT_ACTIVE;
                                (void) free_and_strdup(&u->substate, "listening");
                        }
                        break;
                }
                case UNIT_SERVICE: {
                        usec_t remaining = u->deadline > 0 ?
                                MAX(usec_sub_unsigned(u->deadline, now(CLOCK_MONOTONIC)), (usec_t) 1) :
                                u->timeout_start_usec;
                        bool post = streq_ptr(u->substate, "stop-post");

                        if (u->control_pid > 0 && (u->control_starttime == 0 ||
                            !pid_starttime_matches(u->control_pid, u->control_starttime)))
                                u->control_pid = 0;
                        if (u->active_state == UNIT_DEACTIVATING) {
                                u->stop_requested = true;
                                u->phase = PHASE_STOPPING;
                                u->running_phase = post ? PHASE_STOP_POST : PHASE_STOP;
                                if (u->control_pid > 0) {
                                        if (!u->poll_source)
                                                (void) unit_watch_external_pid(u);
                                        (void) unit_arm_timeout(u, remaining);
                                } else if (u->main_pid > 0 && STRPTR_IN_SET(u->substate, "stop-sigterm", "stop-sigkill"))
                                        (void) unit_arm_timeout(u, remaining);
                                else if (u->main_pid > 0)
                                        unit_enter_stop_signal(u, KILL_TERMINATE, true);
                                else
                                        unit_stop_settle(u, streq_ptr(u->result, "success"));
                                break;
                        }
                        if (u->control_pid > 0) {
                                /* An interrupted pre/post chain cannot safely be replayed. */
                                (void) kill_and_sigcont(u->control_pid, SIGTERM);
                                u->control_pid = 0;
                        }
                        if (streq_ptr(u->substate, "auto-restart")) {
                                u->phase = PHASE_AUTO_RESTART;
                                if (sd_event_add_time_relative(m->event, &u->timeout_source, CLOCK_MONOTONIC,
                                                               remaining, 0, unit_restart_handler, u) < 0)
                                        unit_mark_failed(u, "resources");
                        } else if (u->main_pid > 0 && u->main_pid_external) {
                                if (u->active_state == UNIT_ACTIVATING) {
                                        u->phase = PHASE_MAIN;
                                        u->running_phase = PHASE_START;
                                        if (IN_SET(u->service_kind, SERVICE_NOTIFY, SERVICE_DBUS) &&
                                            streq_ptr(u->substate, "start"))
                                                (void) unit_arm_timeout(u, remaining);
                                        else {
                                                unit_set_result(u, "protocol");
                                                u->phase = PHASE_STOPPING;
                                                unit_enter_stop_signal(u, KILL_TERMINATE, false);
                                        }
                                } else {
                                        u->active_state = UNIT_ACTIVE;
                                        (void) free_and_strdup(&u->substate, "running");
                                }
                        } else if (u->active_state == UNIT_ACTIVE && u->remain_after_exit &&
                                   u->service_kind == SERVICE_ONESHOT && streq_ptr(u->substate, "exited"))
                                break; /* Completed on this boot, no process to reattach. */
                        else if (!IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED)) {
                                u->active_state = UNIT_INACTIVE;
                                (void) free_and_strdup(&u->substate, "dead");
                        }
                        break;
                }
                default:
                        /* Targets are re-established by the default-target
                         * start transaction; timer/path stamps and inotify
                         * watches do not survive a restart. Reset so the
                         * start job runs again. */
                        u->active_state = UNIT_INACTIVE;
                        (void) free_and_strdup(&u->substate, "dead");
                        break;
                }
        }
        /* Re-attach surviving services to their sockets (watch off while the
         * service owns the queue), mirroring socket_trigger_notify(). */
        for (Unit *u = m->units; u; u = u->next)
                if (u->type == UNIT_SERVICE && u->active_state == UNIT_ACTIVE)
                        socket_service_notify(u);
        for (Unit *u = m->units; u; u = u->next)
                (void) unit_save_state(u);
        return 0;
}

int manager_reload(Manager *m) {
        for (Unit *u = m->units; u; u = u->next) {
                int r;

                if (u->transient)
                        continue;
                if (u->load_state == UNIT_STUB)
                        continue;
                /* Busy targets consume one-shot rules without advancing LastTriggerUSec.
                 * Preserve those rules across reload, but allow edited deadlines to fire. */
                TimerSpec *previous = NULL;
                if (u->type == UNIT_TIMER && u->active_state == UNIT_ACTIVE) {
                        if (streq_ptr(u->substate, "running"))
                                timer_consume_elapsed(u);
                        previous = TAKE_PTR(u->timers);
                }
                u->load_state = UNIT_STUB;
                r = unit_load(u);
                for (TimerSpec *old = previous; old; old = old->next)
                        if (old->disabled)
                                for (TimerSpec *t = u->timers; t; t = t->next)
                                        if (old->usec == t->usec && streq(old->kind, t->kind))
                                                t->disabled = true;
                timer_spec_free(previous);

                if (u->start_requested && u->load_state != UNIT_LOADED && u->phase == PHASE_IDLE) {
                        u->start_requested = false;
                        manager_finish_job(m, u, "failed");
                }
                if (r >= 0 && u->type == UNIT_PATH && u->active_state == UNIT_ACTIVE) {
                        Unit *target = u->path_unit ? manager_get_unit(m, u->path_unit) : NULL;
                        if (!target || IN_SET(target->active_state, UNIT_INACTIVE, UNIT_FAILED))
                                r = path_arm(u);
                }
                if (r >= 0 && u->type == UNIT_TIMER && u->active_state == UNIT_ACTIVE) {
                        r = timer_setup_persistent(u);
                        if (r >= 0)
                                r = timer_arm(u);
                }
                if (r >= 0 && u->type == UNIT_SOCKET && u->active_state == UNIT_ACTIVE && u->bound_before_reload) {
                        socket_warn_changed_listeners(u);
                        Unit *service = u->socket_service ? manager_get_unit(m, u->socket_service) : NULL;
                        if (!service || IN_SET(service->active_state, UNIT_INACTIVE, UNIT_FAILED)) {
                                u->socket_triggered = false;
                                socket_watch_fds(u, true);
                                unit_set_state(u, UNIT_ACTIVE, "listening");
                        }
                }
                if (r < 0)
                        log_warning_errno(r, "%s: failed to reload unit: %m", u->name);
        }
        /* Reload can introduce cycles between jobs that are still waiting.
         * Check each ordering direction separately and leave running hooks alone. */
        bool stopping;
        FOREACH_ARGUMENT(stopping, true, false) {
                _cleanup_set_free_ Set *visiting = NULL, *done = NULL;

                for (Unit *u = m->units; u; u = u->next) {
                        if (!(stopping ? u->deferred_stop : u->start_requested))
                                continue;
                        if (visit_order(u, NULL, stopping, &visiting, &done) >= 0)
                                continue;

                        Unit *pending;
                        SET_FOREACH(pending, visiting) {
                                if (stopping)
                                        pending->deferred_stop = false;
                                else {
                                        pending->start_requested = false;
                                        pending->start_dependency_failed = true;
                                }
                                manager_finish_job(m, pending, "dependency");
                                if (!stopping)
                                        unit_resume_triggers(pending);
                        }
                        visiting = set_free(visiting);
                }
        }
        return 0;
}

void manager_request_shutdown(Manager *m) {
        m->shutting_down = true;
        for (Unit *u = m->units; u; u = u->next) {
                u->start_requested = false;
                u->deferred_stop = false;
                u->restart_after_stop = false;
                if (u->job && u->job->kind != JOB_STOP)
                        manager_finish_job(m, u, "canceled");
                if (!IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED) || u->main_pid > 0)
                        (void) unit_stop_now(u);
        }
        /* The daemon loop keeps pumping until all stop jobs settle; do not
         * run the event loop re-entrantly from a signal callback here. */
}
