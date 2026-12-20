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
#include "manager-internal.h"

static int manager_dispatch_notify_fd(
                sd_event_source *s _unused_,
                int fd,
                uint32_t revents _unused_,
                void *userdata);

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
        if (is_inactive)
                unit_release_directories(u);
        u->active_state = active;
        if (changed)
                unit_update_supervision(u);
        if (free_and_strdup(&u->substate, substate) < 0)
                log_oom();
        if (changed && u->manager)
                (void) unit_save_state(u);
        if (changed)
                bus_unit_send_change(u);
        if (changed && !u->manager->shutting_down) {
                if (is_inactive && (!was_inactive || active == UNIT_FAILED))
                        unit_propagate_state(u);
                socket_service_notify(u);
                trigger_service_notify(u);
        }
}

void unit_set_result(Unit *u, const char *result) {
        if (free_and_strdup(&u->result, result) < 0)
                log_oom();
}

void unit_set_status(Unit *u, const char *status) {
        int r = free_and_strdup(&u->status_text, status);
        if (r < 0)
                log_oom();
        else if (r > 0)
                (void) unit_save_state(u);
}

void unit_clear_running_command(Unit *u) {
        u->running_command = NULL;
        u->executing_chain = command_free(u->executing_chain);
}

void unit_mark_failed(Unit *u, const char *result) {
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

/* --- notify socket ---------------------------------------------------------- */

void unit_set_pid(Unit *u, pid_t *slot, pid_t pid) {
        Manager *m = u->manager;
        pid_t previous = *slot;

        *slot = pid;
        if (previous > 0 && previous != u->main_pid && previous != u->control_pid)
                hashmap_remove_value(m->units_by_pid, PID_TO_PTR(previous), u);
        if (pid > 0 && hashmap_ensure_put(&m->units_by_pid, NULL, PID_TO_PTR(pid), u) < 0)
                log_warning("%s: failed to index PID " PID_FMT, u->name, pid);
}

static Unit* manager_find_unit_by_pid(Manager *m, pid_t pid) {
        /* Resolve the nearest tracked ancestor once, even for helper notifications. */
        for (unsigned depth = 0; depth <= 16 && pid > 1; depth++) {
                Unit *u = hashmap_get(m->units_by_pid, PID_TO_PTR(pid));
                if (u)
                        return u;
                pid_t parent;
                if (get_process_ppid(pid, &parent) < 0 || parent == getpid_cached())
                        break;
                pid = parent;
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
        Unit *u = manager_find_unit_by_pid(m, ucred->pid);
        if (!u)
                return 0;
        if (u->notify_access == NOTIFY_NONE)
                return 0;
        if (u->notify_access == NOTIFY_MAIN && ucred->pid != u->main_pid)
                return 0;
        if (u->notify_access == NOTIFY_EXEC &&
            ucred->pid != u->main_pid && ucred->pid != u->control_pid)
                return 0;

        /* Commit all changes from one datagram together, including nested state transitions. */
        u->defer_state_save = true;
        for (const char *p = buf;;) {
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

                if (u->reload_requested && u->reload_begin > 0 && streq(line, "RELOADING") && streq(eq, "1")) {
                        const char *t = find_line_startswith(buf, "MONOTONIC_USEC=");
                        if (t) {
                                _cleanup_free_ char *stamp = strndup(t, strcspn(t, "\n"));
                                uint64_t timestamp;
                                if (stamp && safe_atou64(stamp, &timestamp) >= 0 && timestamp >= u->reload_begin)
                                        u->reload_acknowledged = true;
                        }
                }
                unit_notify(u, line, eq);
        }
        u->defer_state_save = false;
        if (u->state_dirty) {
                u->state_dirty = false;
                (void) unit_save_state(u);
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

void unit_resume_triggers(Unit *u) {
        socket_service_notify(u);
        for (Unit *p = u->manager->units; p; p = p->next) {
                if (p->active_state != UNIT_ACTIVE)
                        continue;
                if (p->type == UNIT_PATH && p->path_unit &&
                    manager_get_unit(u->manager, p->path_unit) == u && !p->path_source &&
                    path_arm_full(p, false) < 0)
                        unit_mark_failed(p, "resources");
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
static bool unit_conditions_met(Unit *u, bool assertion) {
        bool has_trigger = false, trigger_met = false;

        for (UnitCondition *c = u->conditions; c; c = c->next) {
                const char *kind = startswith(c->kind, assertion ? "Assert" : "Condition");
                struct stat st;
                bool met;

                if (!kind)
                        continue;
                if (streq(kind, "PathExists"))
                        met = access(c->argument, F_OK) >= 0;
                else if (streq(kind, "PathExistsGlob"))
                        met = glob_exists(c->argument) > 0;
                else if (streq(kind, "DirectoryNotEmpty"))
                        met = dir_is_empty_at(AT_FDCWD, c->argument, true) == 0;
                else if (streq(kind, "PathIsSymbolicLink"))
                        met = lstat(c->argument, &st) >= 0 && S_ISLNK(st.st_mode);
                else if (stat(c->argument, &st) < 0)
                        met = false;
                else if (streq(kind, "PathIsDirectory"))
                        met = S_ISDIR(st.st_mode);
                else if (streq(kind, "FileNotEmpty"))
                        met = S_ISREG(st.st_mode) && st.st_size > 0;
                else
                        met = S_ISREG(st.st_mode) && (st.st_mode & 0111);
                if (c->negate)
                        met = !met;
                c->result = met ? 1 : -1;
                if (c->trigger) {
                        has_trigger = true;
                        trigger_met = trigger_met || met;
                } else if (!met)
                        return false;
        }
        return !has_trigger || trigger_met;
}

bool unit_trigger_allowed(Unit *u) {
        u->trigger_limit.interval = u->trigger_interval;
        u->trigger_limit.burst = u->trigger_burst;
        if (ratelimit_below(&u->trigger_limit))
                return true;

        if (u->type == UNIT_SOCKET)
                socket_close_fds(u);
        else
                path_disarm(u);
        unit_mark_failed(u, "trigger-limit-hit");
        return false;
}

int unit_start_now(Unit *u) {
        int r;

        if (u->load_state == UNIT_MASKED)
                return -ESHUTDOWN;
        if (u->load_state != UNIT_LOADED)
                return -ENOENT;
        if (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE)
                return 0;

        u->stop_requested = false;
        if (sd_id128_randomize(&u->invocation_id) < 0)
                return -EIO;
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
        for (UnitCondition *c = u->conditions; c; c = c->next)
                c->result = 0;
        u->assert_result = true;
        u->condition_result = unit_conditions_met(u, false);
        u->conditions_checked = true;
        if (!u->condition_result) {
                log_info("%s: starting was skipped because of an unmet condition check.", u->name);
                unit_set_result(u, "condition");
                unit_enter_dead(u, true);
                return 0;
        }

        u->assert_result = unit_conditions_met(u, true);
        if (!u->assert_result) {
                u->start_dependency_failed = true;
                manager_finish_job(u->manager, u, "assert");
                unit_resume_triggers(u);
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

        if (IN_SET(u->type, UNIT_TARGET, UNIT_SLICE)) {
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
                r = unit_prepare_directories(u);
                if (r < 0)
                        return r;
                u->reload_begin = 0;
                u->reload_requested = false;
                u->status_text = mfree(u->status_text);
                u->runtime_extension = 0;
                u->watchdog_timestamp = (dual_timestamp) {};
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
        if (u->reload_begin > 0) {
                u->reload_begin = 0;
                u->reload_requested = false;
        }
        if (u->phase == PHASE_STOPPING) {
                /* An explicit stop may supersede cleanup for a failed start. */
                (void) unit_save_state(u);
                return 0;
        }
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

/* --- transient unit garbage collection ------------------------------------
 * unit_may_gc()/unit_gc_sweep() in the pinned src/core/unit.c: a transient
 * unit is released once it is inactive (or failed with
 * CollectMode=inactive-or-failed), has no job, no processes, no client
 * reference, and no active unit depends on it. */

static bool unit_may_gc(Unit *u) {
        if ((!u->transient && !u->connection_instance) || u->job || u->start_requested || u->stop_requested ||
            u->phase != PHASE_IDLE || u->main_pid > 0 || u->control_pid > 0 ||
            u->restart_after_stop)
                return false;
        /* A stopped unit is kept until something releases it explicitly
         * (CollectMode=inactive-or-failed, or the last client reference
         * going away after one was held): systemctl stop/start/restart of a
         * transient service must keep working after it settled. */
        if (!u->connection_instance && !u->collect_inactive_or_failed && !u->was_referenced)
                return false;
        if (bus_unit_ref_count(u) > 0)
                return false;
        if (u->connection_instance || u->collect_inactive_or_failed) {
                if (!IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED))
                        return false;
        } else if (u->active_state != UNIT_INACTIVE)
                return false;

        for (Unit *other = u->manager->units; other; other = other->next) {
                if (other == u || (!other->job && !unit_is_busy(other) &&
                                   IN_SET(other->active_state, UNIT_INACTIVE, UNIT_FAILED)))
                        continue;
                if (streq_ptr(other->timer_unit, u->name) || streq_ptr(other->path_unit, u->name) ||
                    streq_ptr(other->socket_service, u->name))
                        return false;
                for (Dependency *d = other->dependencies; d; d = d->next)
                        if (IN_SET(d->kind, DEP_REQUIRES, DEP_REQUISITE, DEP_WANTS, DEP_BINDS_TO, DEP_PART_OF) &&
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
        Unit *exact = hashmap_get(m->units_by_name, name);

        if (exact && (exact->transient || exact->active_state != UNIT_INACTIVE || exact->job ||
                      (exact->load_state == UNIT_LOADED && exact->fragment_path && is_symlink(exact->fragment_path) == 0)))
                return exact;
        *ret_target = unit_alias_target(m, name);
        if (!*ret_target)
                return exact;
        return hashmap_get(m->units_by_name, *ret_target);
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

        m->default_umask = umask(0077);
        umask(m->default_umask);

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
        hashmap_free(m->units_by_name);
        hashmap_free(m->units_by_pid);
        hashmap_free(m->jobs_by_id);
        strv_free(m->unit_paths);
        strv_free(m->environment);
        free(m->runtime_root);
        free(m->state_path);
        free(m->default_target);
        sd_event_source_disable_unref(m->notify_source);
        safe_close(m->notify_fd);
        sd_event_source_disable_unref(m->journal_drain);
        sd_event_unref(m->event);
        return mfree(m);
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
                usec_t old_watchdog = u->watchdog_usec, old_runtime = u->runtime_max_usec;
                u->load_state = UNIT_STUB;
                r = unit_load(u);
                if (r >= 0) {
                        /* Unchanged reloads must not grant extra time to a stalled daemon. */
                        if (u->watchdog_usec != old_watchdog)
                                u->watchdog_timestamp = (dual_timestamp) {};
                        if (u->runtime_max_usec != old_runtime && u->runtime_extension > 0) {
                                u->runtime_extension = 0;
                                (void) unit_save_state(u);
                        }
                        unit_update_supervision(u);
                }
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
                        if (!target || IN_SET(target->active_state, UNIT_INACTIVE, UNIT_FAILED)) {
                                r = path_arm(u);
                                if (r < 0)
                                        unit_mark_failed(u, "resources");
                        }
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
        /* Rebuild requirements only for starts still waiting on ordering.
         * Do not replay hooks or replace the client's job. */
        for (Unit *u = m->units; u; u = u->next)
                if (u->start_requested && u->phase == PHASE_IDLE && u->job &&
                    u->job->kind == JOB_START && request_start_closure(u) < 0) {
                        u->start_requested = false;
                        u->start_dependency_failed = true;
                        manager_finish_job(m, u, "dependency");
                        unit_resume_triggers(u);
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
                u->deferred_stop = !IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED) ||
                                   u->main_pid > 0 || u->control_pid > 0 || u->phase != PHASE_IDLE;
        }

        /* A reload may have introduced an ordering cycle among active units.
         * Break only the cyclic wait so PID 1 can still exit. */
        _cleanup_set_free_ Set *visiting = NULL, *done = NULL;
        for (Unit *u = m->units; u; u = u->next) {
                if (!u->deferred_stop || visit_order(u, NULL, true, &visiting, &done) >= 0)
                        continue;
                visiting = set_free(visiting);
                u->deferred_stop = false;
                (void) unit_stop_now(u);
        }
        /* The daemon loop keeps pumping until all stop jobs settle; do not
         * run the event loop re-entrantly from a signal callback here. */
}
