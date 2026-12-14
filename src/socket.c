/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/net.h>
#include <unistd.h>

#include "sd-daemon.h"

#include "alloc-util.h"
#include "dirent-util.h"
#include "fd-util.h"
#include "fileio.h"
#include "format-util.h"
#include "fs-util.h"
#include "log.h"
#include "mkdir.h"
#include "parse-util.h"
#include "path-util.h"
#include "process-util.h"
#include "socket-util-lite.h"
#include "stat-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "user-util-lite.h"
#include "manager-internal.h"

static int socket_dispatch_io(
                sd_event_source *s _unused_,
                int fd _unused_,
                uint32_t revents _unused_,
                void *userdata);

/* --- socket units ----------------------------------------------------------- */

static int socket_listen_type(const char *kind) {
        if (streq(kind, "Stream"))
                return SOCK_STREAM;
        if (streq(kind, "Datagram"))
                return SOCK_DGRAM;
        if (streq(kind, "SequentialPacket"))
                return SOCK_SEQPACKET;
        return -EOPNOTSUPP;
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

static int socket_open_fifo(SocketListen *s, mode_t mode) {
        _cleanup_close_ int fd = -EBADF;
        struct stat st;
        int r;

        if (!path_is_absolute(s->address))
                return -EINVAL;
        r = mkdir_parents(s->address, 0755);
        if (r < 0)
                return r;
        if (mkfifo(s->address, mode) < 0 && errno != EEXIST)
                return -errno;
        fd = open(s->address, O_RDWR|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
        if (fd < 0)
                return -errno;
        if (fstat(fd, &st) < 0)
                return -errno;
        if (!S_ISFIFO(st.st_mode))
                return -EINVAL;
        if (fchmod(fd, mode) < 0)
                return -errno;
        return TAKE_FD(fd);
}

/* Keep ownership with the bound listener across configuration reloads. */
static int socket_create_links(Unit *u, SocketListen *s) {
        STRV_FOREACH(path, u->symlinks) {
                struct stat st;
                int r;

                (void) mkdir_parents(*path, 0755);
                r = symlink_idempotent(s->address, *path, false);
                if (r < 0) {
                        log_warning_errno(r, "%s: cannot link %s to %s, ignoring: %m", u->name, *path, s->address);
                        continue;
                }
                if (lstat(*path, &st) < 0 || !S_ISLNK(st.st_mode))
                        continue;

                _cleanup_free_ char *copy = strdup(*path);
                if (!copy)
                        return -ENOMEM;
                SocketLink *link = new(SocketLink, 1);
                if (!link)
                        return -ENOMEM;
                *link = (SocketLink) {
                        .path = TAKE_PTR(copy),
                        .device = st.st_dev,
                        .inode = st.st_ino,
                        .next = s->links,
                };
                s->links = link;
        }
        return 0;
}

int socket_open_fds(Unit *u, Unit *adopted) {
        _cleanup_free_ struct passwd *pw = NULL;
        _cleanup_free_ struct group *gr = NULL;
        if ((u->socket_user && lite_getpwnam(u->socket_user, &pw) < 0) ||
            (u->socket_group && lite_getgrnam(u->socket_group, &gr) < 0))
                return -ESRCH;
        int r;

        for (SocketListen *s = u->bound_before_reload ?: u->listen; s; s = s->next) {
                SocketAddress a;
                int type;

                if (s->fd >= 0)
                        continue;
                if (u->accept && !STR_IN_SET(s->kind, "Stream", "SequentialPacket"))
                        return -EINVAL;
                if (streq(s->kind, "FIFO"))
                        s->fd = socket_open_fifo(s, u->socket_mode);
                else {
                        type = socket_listen_type(s->kind);
                        if (type < 0) {
                                log_warning("%s: unsupported Listen%s=, ignoring.", u->name, s->kind);
                                continue;
                        }
                        r = sockaddr_listen_parse(&a, s->address);
                        if (r < 0)
                                return log_error_errno(r, "%s: failed to parse listen address %s: %m", u->name, s->address);
                        /* Close only our fallback. The normal stale-socket check below
                         * protects a live listener that has replaced it in the meantime. */
                        if (path_equal(s->address, JOURNAL_SOCKET_PATH))
                                u->manager->journal_drain = sd_event_source_disable_unref(u->manager->journal_drain);

                        a.type = type;
                        s->fd = sockaddr_listen_open(&a, SOCK_CLOEXEC|SOCK_NONBLOCK,
                                                     u->backlog ?: SOMAXCONN, 0755, u->socket_mode, u->pass_credentials);
                        if (s->fd == -EADDRINUSE && service_holds_unix_socket(adopted, s->address, type)) {
                                u->socket_bind_deferred = true;
                                continue;
                        }
                }
                if (s->fd < 0)
                        return log_error_errno(s->fd, "%s: failed to listen on %s: %m", u->name, s->address);

                struct stat st;
                if (s->address[0] == '/' && lstat(s->address, &st) >= 0 &&
                    (S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode))) {
                        s->device = st.st_dev;
                        s->inode = st.st_ino;
                        if ((pw || gr) && lchown(s->address, pw ? pw->pw_uid : (uid_t) -1,
                                                 gr ? gr->gr_gid : (gid_t) -1) < 0)
                                return -errno;
                }
                if (s->address[0] == '/') {
                        r = socket_create_links(u, s);
                        if (r < 0)
                                return r;
                }
                r = sd_event_add_io(u->manager->event, &s->source, s->fd, EPOLLIN,
                                    socket_dispatch_io, u);
                if (r < 0)
                        return r;
                /* Upstream socket_watch_fds(): bound level-triggered polling
                 * so a service that has not drained its queue yet cannot
                 * monopolize the event loop. Accept=no defaults: 15/2s. */
                (void) sd_event_source_set_ratelimit(s->source, 2 * USEC_PER_SEC, u->accept ? 150 : 15);
        }
        return 0;
}

static bool socket_list_contains(SocketListen *list, const SocketListen *endpoint) {
        for (SocketListen *s = list; s; s = s->next)
                if (streq(s->kind, endpoint->kind) && streq(s->address, endpoint->address))
                        return true;
        return false;
}

void socket_warn_changed_listeners(Unit *u) {
        for (SocketListen *s = u->listen; s; s = s->next)
                if (!socket_list_contains(u->bound_before_reload, s))
                        log_warning("%s: restart required to listen on %s (%s).", u->name, s->address, s->kind);
        for (SocketListen *s = u->bound_before_reload; s; s = s->next)
                if (!socket_list_contains(u->listen, s))
                        log_warning("%s: restart required to close %s (%s).", u->name, s->address, s->kind);
}

void socket_watch_fds(Unit *u, bool enabled) {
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

void socket_close_fds(Unit *u) {
        u->socket_retry_source = sd_event_source_disable_unref(u->socket_retry_source);
        for (SocketListen *s = u->bound_before_reload ?: u->listen; s; s = s->next) {
                s->source = sd_event_source_disable_unref(s->source);
                while (s->links) {
                        SocketLink *link = s->links;
                        _cleanup_free_ char *target = NULL;
                        struct stat st;

                        s->links = link->next;
                        if (u->remove_on_stop && lstat(link->path, &st) >= 0 && S_ISLNK(st.st_mode) &&
                            st.st_dev == link->device && st.st_ino == link->inode &&
                            readlink_malloc(link->path, &target) >= 0 && streq(target, s->address))
                                (void) unlink(link->path);
                        free(link->path);
                        free(link);
                }
                if (s->fd >= 0) {
                        struct stat st;
                        if (u->remove_on_stop && s->address[0] == '/' && lstat(s->address, &st) >= 0 &&
                            (S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode)) && st.st_dev == s->device && st.st_ino == s->inode)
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

static unsigned count_connections(Unit *u, const char *source) {
        unsigned count = 0;

        for (Unit *other = u->manager->units; other; other = other->next)
                if (streq_ptr(other->connection_socket, u->name) &&
                    (!source || streq_ptr(other->connection_source, source)) &&
                    (other->job || !IN_SET(other->active_state, UNIT_INACTIVE, UNIT_FAILED)))
                        count++;
        return count;
}

unsigned socket_connection_count(Unit *u) {
        return count_connections(u, NULL);
}

static int connection_source(int fd, char buf[static INET6_ADDRSTRLEN]) {
        union sockaddr_union sa;
        socklen_t len = sizeof sa;
        struct ucred cred;

        if (getpeername(fd, &sa.sa, &len) < 0)
                return -errno;
        if (sa.sa.sa_family == AF_UNIX) {
                int r = getpeercred(fd, &cred);
                if (r < 0)
                        return r;
                snprintf(buf, INET6_ADDRSTRLEN, "uid:" UID_FMT, cred.uid);
                return 0;
        }
        if (!IN_SET(sa.sa.sa_family, AF_INET, AF_INET6))
                return -EAFNOSUPPORT;
        const void *addr = sa.sa.sa_family == AF_INET ? (void*) &sa.in.sin_addr : (void*) &sa.in6.sin6_addr;
        return inet_ntop(sa.sa.sa_family, addr, buf, INET6_ADDRSTRLEN) ? 0 : -errno;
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
        if (u->accept) {
                _cleanup_close_ int connection = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
                _cleanup_free_ char *name = NULL;
                char id[DECIMAL_STR_MAX(uint64_t)];

                if (connection < 0)
                        return 0;
                char source[INET6_ADDRSTRLEN];
                if (connection_source(connection, source) < 0 ||
                    socket_connection_count(u) >= u->max_connections ||
                    (u->max_connections_per_source > 0 &&
                     count_connections(u, source) >= u->max_connections_per_source)) {
                        u->n_refused++;
                        return 0;
                }
                if (!unit_trigger_allowed(u))
                        return 0;
                xsprintf(id, "%" PRIu64, ++u->manager->next_connection_id);
                if (unit_name_replace_instance(u->socket_service, id, &name) < 0)
                        return 0;
                service = manager_load_unit(u->manager, name);
                if (!service || service->load_state != UNIT_LOADED || service->job ||
                    service->active_state != UNIT_INACTIVE)
                        return 0;
                if (free_and_strdup(&service->connection_socket, u->name) < 0 ||
                    free_and_strdup(&service->connection_source, source) < 0)
                        return -ENOMEM;
                service->connection_instance = true;
                u->n_accepted++;
                service->connection_fd = TAKE_FD(connection);
                j = manager_enqueue_job(u->manager, service, JOB_START);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(u->manager, j);
                return 0;
        }
        service = socket_service_unit(u);
        if (!service || service->load_state != UNIT_LOADED)
                return 0;
        if (service->active_state == UNIT_ACTIVE || service->start_requested ||
            service->phase != PHASE_IDLE)
                return 0;

        if (!unit_trigger_allowed(u))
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
void socket_service_notify(Unit *service) {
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
int unit_collect_socket_fds(Unit *u, int **ret_fds, char ***ret_names, size_t *ret_n) {
        _cleanup_free_ int *fds = NULL;
        _cleanup_strv_free_ char **names = NULL;
        size_t n = 0;

        if (u->connection_fd >= 0) {
                fds = new(int, 1);
                if (!fds || strv_extend(&names, "connection") < 0)
                        return -ENOMEM;
                fds[n++] = u->connection_fd;
        }
        for (Unit *other = u->manager->units; other; other = other->next) {
                if (other->type != UNIT_SOCKET || other->accept || other->active_state != UNIT_ACTIVE)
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

int unit_start_socket(Unit *u) {
        int r = socket_open_fds(u, NULL);
        if (r < 0) {
                socket_close_fds(u);
                return r;
        }
        unit_start_post_or_running(u);
        return 0;
}
