/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#if HAVE_PIDFD_OPEN
#include <sys/pidfd.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

#include "alloc-util.h"
#include "chase.h"
#include "dirent-util.h"
#include "env-file.h"
#include "env-util.h"
#include "fd-util.h"
#include "fileio.h"
#include "fs-util.h"
#include "io-util.h"
#include "log.h"
#include "missing_syscall.h"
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

static int unit_write_state(Unit *u) {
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
                        return -errno;
                return 0;
        }
        _cleanup_free_ char *directories = strv_join_full(u->created_directories, "\n", "directory=", false);
        if (!directories)
                return -ENOMEM;
        _cleanup_strv_free_ char **consumed = NULL;
        for (TimerSpec *t = u->timers; t; t = t->next)
                if (t->disabled && STR_IN_SET(t->kind, "OnActiveSec", "OnBootSec") &&
                    strv_extendf(&consumed, "consumed=%s:%" PRIu64, t->kind, t->usec) < 0)
                        return -ENOMEM;
        _cleanup_free_ char *rules = consumed ? strv_join(consumed, "\n") : NULL;
        if (consumed && !rules)
                return -ENOMEM;
        sd_id128_t boot;
        if (asprintf(&content,
                     "boot=%s\nformat=1\nstop_requested=%i\ninvocation=%s\nactive=%s\nsub=%s\nresult=%s\nmain_pid=" PID_FMT "\n"
                     "exec_pid=" PID_FMT "\nmain_starttime=%" PRIu64 "\ndeadline=%" PRIu64 "\n"
                     "runtime_extension=%" PRIu64 "\nruntime_limit=%" PRIu64 "\n"
                     "control_pid=" PID_FMT "\ncontrol_starttime=%" PRIu64 "\n"
                     "start_ts=%" PRIu64 "\nexit_ts=%" PRIu64 "\n"
                     "active_ts=%" PRIu64 "\ninactive_ts=%" PRIu64 "\n"
                     "activated=%" PRIu64 "\ntrigger_real=%" PRIu64 "\ntrigger_mono=%" PRIu64 "\n"
                     "code=%d\nexit_status=%d\nstart_mono=%" PRIu64 "\nexit_mono=%" PRIu64 "\n"
                     "active_mono=%" PRIu64 "\ninactive_mono=%" PRIu64 "\n"
                     "inactive_exit=%" PRIu64 "\ninactive_exit_mono=%" PRIu64 "\n"
                     "active_exit=%" PRIu64 "\nactive_exit_mono=%" PRIu64 "\n"
                     "changed=%" PRIu64 "\nchanged_mono=%" PRIu64 "\n%s\n"
                     "%s\nstart_window=%" PRIu64 "\nstarts=%u\nn_restarts=%u\nstatus=%s\n",
                     sd_id128_get_boot(&boot) >= 0 ? SD_ID128_TO_STRING(boot) : "",
                     u->stop_requested, SD_ID128_TO_STRING(u->invocation_id),
                     unit_active_state_to_string(u->active_state),
                     u->substate ?: "dead",
                     u->result ?: "success",
                     u->main_pid, u->exec_main_pid,
                     u->main_pid > 0 ? u->main_pid_starttime : 0, u->deadline,
                     u->runtime_extension, u->runtime_max_usec,
                     u->control_pid, u->control_starttime,
                     u->start_timestamp, u->exit_timestamp,
                     u->active_enter.realtime, u->inactive_enter.realtime,
                     u->activated_monotonic, u->last_trigger_real, u->last_trigger_monotonic,
                     u->exit_code, u->exit_status, u->start_timestamp_monotonic, u->exit_timestamp_monotonic,
                     u->active_enter.monotonic, u->inactive_enter.monotonic,
                     u->inactive_exit.realtime, u->inactive_exit.monotonic,
                     u->active_exit.realtime, u->active_exit.monotonic,
                     u->state_change.realtime, u->state_change.monotonic, directories,
                     rules ?: (u->type == UNIT_TIMER ? "consumed=" : ""),
                     u->restart_window_start, u->n_starts, u->n_restarts,
                     u->status_text ?: "") < 0)
                return -ENOMEM;
        r = write_string_file(fn, content, WRITE_STRING_FILE_CREATE|WRITE_STRING_FILE_ATOMIC);
        if (r < 0)
                return r;
        return 0;
}

int unit_save_state(Unit *u) {
        int r;

        if (u->defer_state_save) {
                u->state_dirty = true;
                return 0;
        }

        r = unit_write_state(u);
        if (r >= 0) {
                if (u->state_save_failed)
                        log_info("%s: State saving resumed.", u->name);
                u->state_save_failed = false;
                u->state_retry_at = 0;
                return 0;
        }

        /* Warn once per outage. Retry the current state, never an obsolete snapshot. */
        if (!u->state_save_failed)
                log_warning_errno(r, "%s: Failed to save state: %m", u->name);
        u->state_save_failed = true;
        /* The daemon already wakes every 100ms. Avoid allocating another
         * event source while resources may be exhausted. */
        if (u->state_retry_at == 0)
                u->state_retry_at = usec_add(now(CLOCK_MONOTONIC), USEC_PER_SEC);
        return r;
}

/* Inspect the same inode we read. Opening a FIFO or device here must never
 * block the manager while the launcher is writing its PID file. */
static pid_t read_daemon_pid(Unit *u) {
        _cleanup_close_ int node = -EBADF, fd = -EBADF;
        _cleanup_fclose_ FILE *f = NULL;
        _cleanup_free_ char *line = NULL;
        struct stat st;
        pid_t pid, parent;

        if (chase(u->pid_file, NULL, CHASE_SAFE|CHASE_NOFOLLOW, NULL, &node) < 0 ||
            fstat(node, &st) < 0 || !S_ISREG(st.st_mode) || (st.st_mode & 0022))
                return 0;
        fd = fd_reopen(node, O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOCTTY);
        if (fd < 0 || take_fdopen_unlocked(&fd, "r", &f) < 0 ||
            read_line(f, 64, &line) <= 0 || parse_pid(line, &pid) < 0 ||
            pid <= 1 || pid == getpid_cached() || pid_is_alive(pid) <= 0)
                return 0;
        for (Unit *other = u->manager->units; other; other = other->next)
                if (pid == other->main_pid || pid == other->control_pid || pid == other->running_pid)
                        return 0;

        if (st.st_uid != geteuid()) {
                char path[DECIMAL_STR_MAX(pid_t) + 16];
                struct stat process;

                snprintf(path, sizeof path, "/proc/" PID_FMT, pid);
                if (stat(path, &process) < 0 || process.st_uid != st.st_uid)
                        return 0;
        }
        if (u->main_pid_starttime == 0 || pid_starttime(pid) < u->main_pid_starttime)
                return 0;
        if (!u->same_pgrp && u->main_pgid > 1 && getpgid(pid) == u->main_pgid)
                return pid;

        /* A new session (e.g. postgres) no longer shares the launcher's
         * group. Require adoption by this manager and the checks above. */
        return get_process_ppid(pid, &parent) >= 0 && parent == getpid_cached() &&
               (st.st_uid == geteuid() || getsid(pid) == pid) ? pid : 0;
}

static int external_pid_exited(Unit *u);

static int pidfd_ready(sd_event_source *s _unused_, int fd _unused_, uint32_t events _unused_, void *userdata) {
        return external_pid_exited(ASSERT_PTR(userdata));
}

/* Keep polling if pidfds are unavailable or blocked by the container. Check birth time
 * again after opening the fd, in case the PID changed hands during setup. */
static bool watch_pidfd(Unit *u) {
        _cleanup_(sd_event_source_unrefp) sd_event_source *source = NULL;
        _cleanup_close_ int fd = pidfd_open(u->main_pid, 0);

        if (fd < 0 || !pid_starttime_matches(u->main_pid, u->main_pid_starttime))
                return false;
        if (sd_event_add_io(u->manager->event, &source, fd, EPOLLIN, pidfd_ready, u) < 0 ||
            sd_event_source_set_io_fd_own(source, true) < 0)
                return false;
        TAKE_FD(fd);
        sd_event_source_disable_unref(u->poll_source);
        u->poll_source = TAKE_PTR(source);
        return true;
}

int unit_poll_handler(sd_event_source *s, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (u->phase == PHASE_STOPPING && u->control_pid > 0 && !u->child_source) {
                if (pid_is_alive(u->control_pid) > 0 && pid_starttime_matches(u->control_pid, u->control_starttime)) {
                        (void) sd_event_source_set_time_relative(s, 50 * USEC_PER_MSEC);
                        (void) sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
                        return 0;
                }
                unit_set_pid(u, &u->control_pid, 0);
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
                pid_t pid;

                if (!u->pid_file) {
                        unit_set_result(u, "protocol");
                        unit_stop_settle(u, false);
                        return 0;
                }
                pid = read_daemon_pid(u);
                if (pid > 0) {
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
                if (watch_pidfd(u))
                        return 0;
                (void) sd_event_source_set_time_relative(s, 200 * USEC_PER_MSEC);
                (void) sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
                return 0;
        }
        return external_pid_exited(u);
}

static int external_pid_exited(Unit *u) {
        u->poll_source = sd_event_source_disable_unref(u->poll_source);
        u->exit_timestamp = now(CLOCK_REALTIME);
        u->exit_timestamp_monotonic = now(CLOCK_MONOTONIC);
        /* The exit status of a non-child cannot be recovered after reaping. */
        u->exit_code = 0;
        u->exit_status = 0;
        if (u->phase == PHASE_MAIN)
                unit_set_result(u, "protocol");
        else if (!u->stop_requested && !u->notified_stop && u->restart_policy == RESTART_ON_FAILURE &&
                 streq_ptr(u->result, "success"))
                unit_set_result(u, "resources");
        unit_set_pid(u, &u->main_pid, 0);
        u->main_pid_starttime = 0;
        u->main_pid_external = false;
        unit_abort_notify_reload(u);
        /* A concurrent control command owns its timeout and finishes the phase. */
        if (u->control_pid > 0)
                return 0;
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        if (u->phase == PHASE_STOPPING && IN_SET(u->kill_mode, KILL_CONTROL_GROUP, KILL_MIXED) && u->send_sigkill)
                (void) unit_kill_group(u, u->final_kill_signal, NULL);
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
        /* Older snapshots cannot distinguish an explicit stop from failure cleanup. */
        bool stop_requested = true;
        pid_t saved_pid = 0;
        usec_t limit = 0, extension = 0;
        sd_id128_t boot;

        /* First pass: the starttime must be known before the pid can be
         * validated, regardless of the line order in the file. */
        const char *id = find_line_startswith(content, "boot=");
        if (!id || sd_id128_get_boot(&boot) < 0 ||
            !startswith(id, SD_ID128_TO_STRING(boot)) || id[32] != '\n')
                return;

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
                if (streq(line, "main_starttime"))
                        (void) safe_atou64(eq, &u->main_pid_starttime);
                else if (streq(line, "control_pid"))
                        (void) parse_pid(eq, &u->control_pid);
                else if (streq(line, "stop_requested"))
                        stop_requested = !streq(eq, "0");
                else if (streq(line, "invocation"))
                        (void) sd_id128_from_string(eq, &u->invocation_id);
                else if (streq(line, "control_starttime"))
                        (void) safe_atou64(eq, &u->control_starttime);
                else if (streq(line, "deadline"))
                        (void) safe_atou64(eq, &u->deadline);
                else if (streq(line, "runtime_extension"))
                        (void) safe_atou64(eq, &extension);
                else if (streq(line, "runtime_limit"))
                        (void) safe_atou64(eq, &limit);
                else if (streq(line, "exec_pid"))
                        (void) parse_pid(eq, &u->exec_main_pid);
                else if (streq(line, "main_pid"))
                        (void) parse_pid(eq, &saved_pid);
        }
        if (limit == u->runtime_max_usec && extension != USEC_INFINITY)
                u->runtime_extension = extension;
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
                        if (saved_pid > 1 && saved_pid != getpid_cached() && u->main_pid_starttime > 0 &&
                            pid_is_alive(saved_pid) > 0 &&
                            pid_starttime_matches(saved_pid, u->main_pid_starttime)) {
                                u->exec_main_pid = saved_pid;
                                unit_set_pid(u, &u->main_pid, saved_pid);
                                u->main_pid_external = true;
                                if (!u->same_pgrp && getpgid(saved_pid) == saved_pid)
                                        u->main_pgid = saved_pid;
                        }
                } else if (streq(line, "start_ts"))
                        (void) safe_atou64(eq, &u->start_timestamp);
                else if (streq(line, "exit_ts"))
                        (void) safe_atou64(eq, &u->exit_timestamp);
                else if (streq(line, "active_ts"))
                        (void) safe_atou64(eq, &u->active_enter.realtime);
                else if (streq(line, "inactive_ts"))
                        (void) safe_atou64(eq, &u->inactive_enter.realtime);
                else if (streq(line, "activated"))
                        (void) safe_atou64(eq, &u->activated_monotonic);
                else if (streq(line, "consumed") && u->type == UNIT_TIMER) {
                        char *sep = strchr(eq, ':');
                        usec_t delay;

                        if (!sep || safe_atou64(sep + 1, &delay) < 0)
                                continue;
                        *sep = 0;
                        if (STR_IN_SET(eq, "OnActiveSec", "OnBootSec"))
                                for (TimerSpec *t = u->timers; t; t = t->next)
                                        if (streq(t->kind, eq) && t->usec == delay)
                                                t->disabled = true;
                } else if (streq(line, "trigger_real"))
                        (void) safe_atou64(eq, &u->last_trigger_real);
                else if (streq(line, "trigger_mono"))
                        (void) safe_atou64(eq, &u->last_trigger_monotonic);
                else if (streq(line, "code"))
                        (void) safe_atoi(eq, &u->exit_code);
                else if (streq(line, "exit_status"))
                        (void) safe_atoi(eq, &u->exit_status);
                else if (streq(line, "start_mono"))
                        (void) safe_atou64(eq, &u->start_timestamp_monotonic);
                else if (streq(line, "exit_mono"))
                        (void) safe_atou64(eq, &u->exit_timestamp_monotonic);
                else if (streq(line, "active_mono"))
                        (void) safe_atou64(eq, &u->active_enter.monotonic);
                else if (streq(line, "inactive_mono"))
                        (void) safe_atou64(eq, &u->inactive_enter.monotonic);
                else if (streq(line, "inactive_exit"))
                        (void) safe_atou64(eq, &u->inactive_exit.realtime);
                else if (streq(line, "inactive_exit_mono"))
                        (void) safe_atou64(eq, &u->inactive_exit.monotonic);
                else if (streq(line, "active_exit"))
                        (void) safe_atou64(eq, &u->active_exit.realtime);
                else if (streq(line, "active_exit_mono"))
                        (void) safe_atou64(eq, &u->active_exit.monotonic);
                else if (streq(line, "changed"))
                        (void) safe_atou64(eq, &u->state_change.realtime);
                else if (streq(line, "changed_mono"))
                        (void) safe_atou64(eq, &u->state_change.monotonic);
                else if (streq(line, "directory") && u->type == UNIT_SERVICE)
                        (void) strv_extend(&u->created_directories, eq);
                else if (streq(line, "start_window"))
                        (void) safe_atou64(eq, &u->restart_window_start);
                else if (streq(line, "starts"))
                        (void) safe_atou(eq, &u->n_starts);
                else if (streq(line, "n_restarts"))
                        (void) safe_atou(eq, &u->n_restarts);
                else if (streq(line, "status") && !isempty(eq))
                        (void) free_and_strdup(&u->status_text, eq);
        }

        if (u->active_state == UNIT_DEACTIVATING)
                u->stop_requested = stop_requested;

        /* Pre-0.5.1 timers have no per-rule record. An elapsed timer exhausted
         * its one-shot rules even if a busy target suppressed the trigger. */
        if (u->type == UNIT_TIMER && u->active_state == UNIT_ACTIVE && !find_line_startswith(content, "consumed="))
                for (TimerSpec *t = u->timers; t; t = t->next)
                        if (STR_IN_SET(t->kind, "OnActiveSec", "OnBootSec") &&
                            (streq_ptr(u->substate, "elapsed") ||
                             usec_add(u->activated_monotonic, t->usec) <= u->last_trigger_monotonic))
                                t->disabled = true;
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

                const char *format = find_line_startswith(content, "format=");
                if (format && !startswith(format, "1\n")) {
                        log_warning("%s: ignoring unsupported snapshot format.", de->d_name);
                        continue;
                }

                u = manager_load_unit(m, de->d_name);
                if (!u)
                        continue;

                unit_deserialize_state(u, content);
                /* Older snapshots only recorded the time ExecStart ran. Use it as the
                 * closest available reference for OnUnitActiveSec= on upgrade. */
                if (!format && !dual_timestamp_is_set(&u->inactive_exit))
                        u->inactive_exit = (dual_timestamp) {
                                .realtime = u->start_timestamp,
                                .monotonic = u->start_timestamp_monotonic,
                        };

                if (u->main_pid > 0 && u->main_pid_external && !u->poll_source)
                        (void) unit_watch_external_pid(u);
        }
        return 0;
}

/* The first manager in this runtime scope establishes the container boot
 * epoch. A daemon restart on the same boot must not shift pending deadlines. */
static int restore_boot_epoch(Manager *m) {
        _cleanup_free_ char *path = path_join(m->state_path, "boot-epoch"), *line = NULL;
        sd_id128_t boot;
        int r;

        if (!path)
                return -ENOMEM;
        r = sd_id128_get_boot(&boot);
        if (r < 0)
                return r;

        const char *id = SD_ID128_TO_STRING(boot);
        if (read_one_line_file(path, &line) >= 0 && startswith(line, id) && line[32] == ':') {
                usec_t epoch;

                if (safe_atou64(line + 33, &epoch) >= 0 && epoch > 0 && epoch <= m->startup_monotonic) {
                        m->boot_monotonic = epoch;
                        return 0;
                }
        }
        return write_string_filef(path, WRITE_STRING_FILE_CREATE|WRITE_STRING_FILE_ATOMIC,
                                  "%s:%" PRIu64, id, m->startup_monotonic);
}

/* manager_coldplug() in the pinned src/core/manager.c: persisted state alone
 * must never make a unit active. After a manager restart the listening fds,
 * event sources and children are gone; a socket left "active (listening)"
 * with no fds accepts connections into a dead backlog and its service is
 * never activated (LISTEN_FDS never handed out). Re-establish the runtime for
 * every restored unit, or reset it so the normal start path runs again. */
int manager_coldplug(Manager *m) {
        int r = restore_boot_epoch(m);
        if (r < 0)
                log_warning_errno(r, "Cannot persist container boot epoch: %m");

        for (Unit *u = m->units; u; u = u->next) {
                if (u->load_state != UNIT_LOADED && !(u->type == UNIT_SERVICE && u->main_pid > 0)) {
                        unit_set_pid(u, &u->control_pid, 0);
                        u->active_state = UNIT_INACTIVE;
                        (void) free_and_strdup(&u->substate, "dead");
                        unit_set_pid(u, &u->main_pid, 0);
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

                        /* Older snapshots may still carry a finite start deadline during ExecStop. */
                        if (u->active_state == UNIT_DEACTIVATING && IN_SET(u->timeout_stop_usec, 0, USEC_INFINITY))
                                remaining = USEC_INFINITY;

                        if (u->control_pid > 0 && (u->control_pid == 1 || u->control_pid == getpid_cached() ||
                            hashmap_get(m->units_by_pid, PID_TO_PTR(u->control_pid)) || u->control_starttime == 0 ||
                            !pid_starttime_matches(u->control_pid, u->control_starttime)))
                                unit_set_pid(u, &u->control_pid, 0);
                        if (u->control_pid > 0)
                                unit_set_pid(u, &u->control_pid, u->control_pid);
                        if (u->active_state == UNIT_DEACTIVATING) {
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
                                pid_t pid = u->control_pid;
                                bool group = !u->same_pgrp && pid > 1 && getpgid(pid) == pid &&
                                             IN_SET(u->kill_mode, KILL_CONTROL_GROUP, KILL_MIXED);

                                if (u->kill_mode != KILL_NONE) {
                                        (void) kill_and_sigcont(pid, u->kill_signal);
                                        if (group && u->kill_mode == KILL_CONTROL_GROUP)
                                                (void) kill(-pid, u->kill_signal);
                                        if (u->send_sigkill)
                                                (void) kill(group ? -pid : pid, u->final_kill_signal);
                                }
                                unit_set_pid(u, &u->control_pid, 0);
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
                        } else if (IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING) &&
                                   u->main_pid_starttime > 0 && STRPTR_IN_SET(u->substate, "running", "reload") &&
                                   IN_SET(u->restart_policy, RESTART_ALWAYS, RESTART_ON_FAILURE)) {
                                /* A previously running process disappeared while we were offline.
                                 * Its exit status is unavailable, just as for a lost adopted PID. */
                                u->exit_code = u->exit_status = 0;
                                unit_set_result(u, "resources");
                                unit_enter_dead(u, false);
                        } else if (u->active_state == UNIT_ACTIVE && u->remain_after_exit &&
                                   streq_ptr(u->substate, "exited") && streq_ptr(u->result, "success"))
                                break; /* Completed on this boot, no process to reattach. */
                        else if (!IN_SET(u->active_state, UNIT_INACTIVE, UNIT_FAILED)) {
                                u->active_state = UNIT_INACTIVE;
                                (void) free_and_strdup(&u->substate, "dead");
                        }
                        break;
                }
                case UNIT_SLICE:
                        /* Logical slices have no kernel resources to reacquire. */
                        if (u->active_state == UNIT_ACTIVE)
                                break;
                        u->active_state = UNIT_INACTIVE;
                        (void) free_and_strdup(&u->substate, "dead");
                        break;
                case UNIT_TIMER:
                        if (u->active_state == UNIT_ACTIVE &&
                            (timer_setup_persistent(u) < 0 || timer_arm(u) < 0))
                                unit_mark_failed(u, "resources");
                        break;
                case UNIT_PATH:
                        if (u->active_state == UNIT_ACTIVE) {
                                if (path_arm(u) < 0)
                                        unit_mark_failed(u, "resources");
                                break;
                        }
                        _fallthrough_;
                default:
                        u->active_state = UNIT_INACTIVE;
                        (void) free_and_strdup(&u->substate, "dead");
                        break;
                }
        }
        for (Unit *u = m->units; u; u = u->next)
                unit_update_supervision(u);

        /* Re-attach surviving services to their sockets (watch off while the
         * service owns the queue), mirroring socket_trigger_notify(). */
        for (Unit *u = m->units; u; u = u->next)
                if (u->type == UNIT_SERVICE && u->active_state == UNIT_ACTIVE)
                        socket_service_notify(u);
        for (Unit *u = m->units; u; u = u->next)
                (void) unit_save_state(u);
        return 0;
}
