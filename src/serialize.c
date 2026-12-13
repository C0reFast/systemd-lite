/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "alloc-util.h"
#include "dirent-util.h"
#include "env-file.h"
#include "env-util.h"
#include "fd-util.h"
#include "fileio.h"
#include "fs-util.h"
#include "io-util.h"
#include "log.h"
#include "mkdir.h"
#include "parse-util.h"
#include "path-util.h"
#include "process-util.h"
#include "signal-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "manager-internal.h"

static bool pid_starttime_matches(pid_t pid, uint64_t start_ticks);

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
        if (u->transient || u->connection_instance)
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
                     "boot=%s\ninvocation=%s\nactive=%s\nsub=%s\nresult=%s\nmain_pid=" PID_FMT "\n"
                     "exec_pid=" PID_FMT "\nmain_starttime=%" PRIu64 "\ndeadline=%" PRIu64 "\n"
                     "control_pid=" PID_FMT "\ncontrol_starttime=%" PRIu64 "\n"
                     "start_ts=%" PRIu64 "\nexit_ts=%" PRIu64 "\n"
                     "active_ts=%" PRIu64 "\ninactive_ts=%" PRIu64 "\n"
                     "n_restarts=%u\nstatus=%s\n",
                     sd_id128_get_boot(&boot) >= 0 ? SD_ID128_TO_STRING(boot) : "",
                     SD_ID128_TO_STRING(u->invocation_id),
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

int unit_poll_handler(sd_event_source *s, uint64_t usec _unused_, void *userdata) {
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
                else if (streq(line, "invocation"))
                        (void) sd_id128_from_string(eq, &u->invocation_id);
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
uint64_t pid_starttime(pid_t pid) {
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
