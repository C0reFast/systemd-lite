/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "dirent-util.h"
#include "exit-status.h"
#include "fd-util.h"
#include "fileio.h"
#include "log.h"
#include "parse-util.h"
#include "process-util.h"
#include "signal-util.h"
#include "string-util.h"
#include "strv.h"
#include "manager-internal.h"

usec_t unit_restart_delay(Unit *u) {
        if (u->restart_steps == 0 || u->restart_usec == 0 || u->n_restarts == 0 ||
            u->restart_max_delay_usec == USEC_INFINITY || u->restart_max_delay_usec <= u->restart_usec)
                return u->restart_usec;
        if (u->n_restarts >= u->restart_steps)
                return u->restart_max_delay_usec;

        long double ratio = (long double) u->restart_max_delay_usec / u->restart_usec;
        long double delay = u->restart_usec * powl(ratio, (long double) u->n_restarts / u->restart_steps);
        return (usec_t) MIN(delay, (long double) u->restart_max_delay_usec);
}

static usec_t watchdog_deadline(Unit *u) {
        return u->watchdog_usec > 0 ? usec_add(u->watchdog_timestamp.monotonic, u->watchdog_usec) : USEC_INFINITY;
}

static usec_t runtime_deadline(Unit *u) {
        if (u->runtime_max_usec == 0 || u->runtime_max_usec == USEC_INFINITY)
                return USEC_INFINITY;
        return MAX(usec_add(u->active_enter.monotonic, u->runtime_max_usec), u->runtime_extension);
}

static int supervision_elapsed(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);
        bool watchdog = watchdog_deadline(u) <= runtime_deadline(u);

        u->supervision_source = sd_event_source_disable_unref(u->supervision_source);
        if (!IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING) || u->main_pid <= 0)
                return 0;
        unit_set_result(u, watchdog ? "watchdog" : "timeout");
        u->reload_requested = false;
        u->reload_begin = 0;
        u->phase = PHASE_STOPPING;
        unit_enter_stop_signal(u, watchdog ? KILL_WATCHDOG : KILL_TERMINATE, false);
        return 0;
}

/* Keep runtime and heartbeat deadlines separate from start/stop and reload timeouts. */
void unit_update_supervision(Unit *u) {
        usec_t deadline = USEC_INFINITY;
        int r;

        if (u->type != UNIT_SERVICE)
                return;
        if (IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING) && u->main_pid > 0) {
                if (u->watchdog_usec > 0 && !dual_timestamp_is_set(&u->watchdog_timestamp))
                        dual_timestamp_now(&u->watchdog_timestamp);
                deadline = MIN(watchdog_deadline(u), runtime_deadline(u));
        }
        if (deadline == USEC_INFINITY) {
                u->supervision_fallback = 0;
                u->supervision_source = sd_event_source_disable_unref(u->supervision_source);
                return;
        }
        if (u->supervision_source)
                r = sd_event_source_set_time(u->supervision_source, deadline);
        else
                r = sd_event_add_time(u->manager->event, &u->supervision_source, CLOCK_MONOTONIC,
                                      deadline, 1, supervision_elapsed, u);
        if (r < 0) {
                if (!u->supervision_fallback)
                        log_warning_errno(r, "%s: polling service supervision deadline: %m", u->name);
                u->supervision_source = sd_event_source_disable_unref(u->supervision_source);
                u->supervision_fallback = deadline;
        } else
                u->supervision_fallback = 0;
}

void unit_check_deadlines(Unit *u, usec_t timestamp) {
        if (u->state_retry_at && timestamp >= u->state_retry_at) {
                u->state_retry_at = 0;
                (void) unit_save_state(u);
        }
        if (u->supervision_fallback) {
                if (timestamp >= u->supervision_fallback) {
                        u->supervision_fallback = 0;
                        (void) supervision_elapsed(NULL, timestamp, u);
                } else
                        unit_update_supervision(u);
        }
}

/* running_phase still identifies ExecStop after its deadline has elapsed. */
static bool unit_in_stop_command(Unit *u) {
        return u->running_phase == PHASE_STOP && streq_ptr(u->substate, "stop");
}

static void unit_clean_control_group(Unit *u, pid_t pid) {
        if (u->same_pgrp || !IN_SET(u->kill_mode, KILL_CONTROL_GROUP, KILL_MIXED))
                return;

        if (u->kill_mode == KILL_CONTROL_GROUP)
                (void) kill(-pid, u->kill_signal);
        if (u->send_sigkill)
                (void) kill(-pid, u->final_kill_signal);
}

static void unit_stop_after_reload(Unit *u) {
        u->reload_requested = false;
        if (u->commands[PHASE_STOP]) {
                if (unit_begin_phase(u, PHASE_STOP) >= 0)
                        return;
                unit_set_result(u, "resources");
        }
        unit_enter_stop_signal(u, u->restart_after_stop ? KILL_RESTART : KILL_TERMINATE,
                               streq_ptr(u->result, "success"));
}

static int unit_timeout_handler(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);
        pid_t pid = u->control_pid > 0 ? u->control_pid : u->main_pid;
        bool stopping = u->phase == PHASE_STOPPING || IN_SET(u->running_phase, PHASE_STOP, PHASE_STOP_POST);

        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        if (u->reload_requested && u->reload_begin > 0) {
                unit_finish_reload(u, "timeout");
                return 0;
        }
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
        if (!streq_ptr(u->result, "watchdog"))
                unit_set_result(u, "timeout");
        /* Cancel only the reload helper. ExecStop still needs the live main process. */
        if (stopping && u->running_phase == PHASE_RELOAD && u->control_pid > 0 &&
            streq_ptr(u->substate, "stop")) {
                bool escalated = streq_ptr(u->reload_result, "timeout");

                u->reload_result = "timeout";
                if (!escalated && u->send_sigkill &&
                    kill_and_sigcont(u->control_pid, u->final_kill_signal) >= 0 &&
                    unit_arm_timeout(u, u->timeout_stop_usec) >= 0)
                        return 0;

                /* Leave the helper to the catch-all reaper, retaining the main watcher. */
                unit_clean_control_group(u, u->control_pid);
                u->child_source = sd_event_source_disable_unref(u->child_source);
                u->exec_source = sd_event_source_disable_unref(u->exec_source);
                u->exec_fd = safe_close(u->exec_fd);
                unit_set_pid(u, &u->control_pid, 0);
                u->running_pid = 0;
                unit_stop_after_reload(u);
                return 0;
        }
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

int unit_arm_timeout(Unit *u, usec_t timeout) {
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        u->deadline = timeout > 0 ? usec_add(now(CLOCK_MONOTONIC), timeout) : USEC_INFINITY;
        (void) unit_save_state(u);
        if (timeout == 0 || timeout == USEC_INFINITY || !u->manager->event)
                return 0;
        return sd_event_add_time_relative(u->manager->event, &u->timeout_source,
                                          CLOCK_MONOTONIC, timeout, 0,
                                          unit_timeout_handler, u);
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
                unit_set_pid(u, &u->control_pid, u->main_pid);
                unit_set_pid(u, &u->main_pid, 0);
                u->main_pid_starttime = 0;
        }

        timeout = IN_SET(phase, PHASE_STOP, PHASE_STOP_POST) ? u->timeout_stop_usec : u->timeout_start_usec;
        /* An unlimited phase must also replace the previous snapshot deadline. */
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

int unit_begin_phase(Unit *u, CommandPhase phase) {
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

static bool exit_matches(const ExitFilter *filter, int code, int status) {
        if (code == CLD_EXITED)
                return status >= 0 && status <= UINT8_MAX && filter->status[status];
        return IN_SET(code, CLD_KILLED, CLD_DUMPED) && status > 0 && status < NSIG && filter->signal[status];
}

static bool restart_policy_matches(Unit *u, bool success) {
        bool abnormal = streq_ptr(u->result, "signal");

        if (exit_matches(&u->prevent_exit, u->exit_code, u->exit_status))
                return false;
        if (exit_matches(&u->force_exit, u->exit_code, u->exit_status))
                return !success || u->service_kind != SERVICE_ONESHOT;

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
                return abnormal || STRPTR_IN_SET(u->result, "timeout", "watchdog");
        case RESTART_ON_ABORT:
                return abnormal;
        case RESTART_ON_WATCHDOG:
                return streq_ptr(u->result, "watchdog");
        default:
                return false;
        }
}

int unit_restart_handler(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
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
        usec_t delay = unit_restart_delay(u);

        u->deadline = usec_add(now(CLOCK_MONOTONIC), delay);
        if (!u->preserve_on_restart)
                unit_release_directories(u);
        u->phase = PHASE_AUTO_RESTART;
        unit_set_state(u, UNIT_ACTIVATING, "auto-restart");
        return sd_event_add_time_relative(u->manager->event, &u->timeout_source, CLOCK_MONOTONIC,
                                          delay, 0, unit_restart_handler, u);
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
        if (IN_SET(u->type, UNIT_TARGET, UNIT_SLICE))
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

void unit_enter_running(Unit *u) {
        unit_enter_running_with_result(u, "done");
}

/* Finish the stop chain: untrack any surviving processes (they are left
 * running) and run ExecStopPost= or settle the unit. */
void unit_stop_settle(Unit *u, bool success) {
        u->poll_source = sd_event_source_disable_unref(u->poll_source);
        u->child_source = sd_event_source_disable_unref(u->child_source);
        u->exec_source = sd_event_source_disable_unref(u->exec_source);
        u->exec_fd = safe_close(u->exec_fd);
        u->main_child_source = sd_event_source_disable_unref(u->main_child_source);
        u->main_exec_fd = safe_close(u->main_exec_fd);
        unit_set_pid(u, &u->main_pid, 0);
        u->main_pid_starttime = 0;
        unit_set_pid(u, &u->control_pid, 0);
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
void unit_enter_stop_signal(Unit *u, KillOperation k, bool success) {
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

void unit_enter_dead(Unit *u, bool success) {
        u->reload_begin = 0;
        u->reload_requested = false;
        u->poll_source = sd_event_source_disable_unref(u->poll_source);
        u->main_child_source = sd_event_source_disable_unref(u->main_child_source);
        u->main_exec_fd = safe_close(u->main_exec_fd);
        u->phase = PHASE_IDLE;
        unit_clear_running_command(u);
        u->start_requested = false;
        unit_set_pid(u, &u->main_pid, 0);
        u->main_pid_starttime = 0;
        unit_set_pid(u, &u->control_pid, 0);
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
void unit_stop_after_exit(Unit *u) {
        u->natural_stop = true;
        if (u->commands[PHASE_STOP]) {
                if (unit_begin_phase(u, PHASE_STOP) >= 0)
                        return;
                if (streq_ptr(u->result, "success"))
                        unit_set_result(u, "resources");
        }
        unit_stop_settle(u, streq_ptr(u->result, "success"));
}

void unit_abort_notify_reload(Unit *u) {
        if (!u->reload_requested || u->reload_begin == 0)
                return;

        /* Main process exit cannot substitute for the READY=1 acknowledgement. */
        u->reload_requested = false;
        u->reload_begin = 0;
        u->reload_result = "protocol";
        if (u->job && u->job->kind == JOB_RELOAD)
                manager_finish_job(u->manager, u, "failed");
}

void unit_finish_reload(Unit *u, const char *result) {
        u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
        u->reload_begin = 0;
        u->reload_requested = false;
        u->reload_result = result;
        if (u->main_pid <= 0 && (!u->remain_after_exit || !streq_ptr(u->result, "success"))) {
                manager_finish_job(u->manager, u, "failed");
                unit_stop_after_exit(u);
        } else
                unit_enter_running_with_result(u, streq(result, "success") || (u->job && u->job->kind == JOB_START) ?
                                                "done" : "failed");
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

int unit_watch_external_pid(Unit *u) {
        sd_event_source *source = NULL;
        int r;

        r = sd_event_add_time_relative(u->manager->event, &source, CLOCK_MONOTONIC, 0, 1, unit_poll_handler, u);
        if (r < 0)
                return r;
        sd_event_source_disable_unref(u->poll_source);
        u->poll_source = source;
        return 0;
}

void unit_adopt_daemon(Unit *u, pid_t pid) {
        pid_t parent;

        if (!u->same_pgrp && getpgid(pid) == pid)
                u->main_pgid = pid;
        u->exec_main_pid = pid;
        unit_set_pid(u, &u->main_pid, pid);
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
                /* Type=exec may have consumed the marker already. Successful EOF
                 * closes exec_fd, so an open descriptor after that callback means failure. */
                exec_failed = (n > 0 && markers[n - 1] == 0) ||
                              (main && u->service_kind == SERVICE_EXEC && !u->exec_handoff && n == 0);
        }
        *exec_fd = safe_close(*exec_fd);

        /* Each control hook owns a separate session. Sweep its group before
         * losing the leader PID, even when the hook itself succeeded. */
        if (!main && phase != PHASE_START)
                unit_clean_control_group(u, pid);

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
        success = (code == CLD_EXITED && status == 0) ||
                  ((main || phase == PHASE_CONDITION) && exit_matches(&u->success_exit, code, status));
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
        if (exec_failed && code == CLD_EXITED)
                log_warning("%s: Failed at step %s (status %d).", u->name,
                            exit_status_to_string(status, EXIT_STATUS_SYSTEMD) ?: "UNKNOWN", status);
        if (ignore_failure)
                success = true;
        /* A previous timeout must not truncate a successful ExecStop chain. */
        if (STRPTR_IN_SET(u->result, "timeout", "watchdog") && phase != PHASE_STOP_POST &&
            (main || !unit_in_stop_command(u)))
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
                unit_set_pid(u, &u->main_pid, 0);
                /* Keep the launcher's birth time until PIDFile= is resolved. */
                if (!(u->service_kind == SERVICE_FORKING && u->pid_file && u->phase == PHASE_MAIN))
                        u->main_pid_starttime = 0;
        } else
                unit_set_pid(u, &u->control_pid, 0);
        if (pid == u->running_pid)
                u->running_pid = 0;
        if (main)
                unit_abort_notify_reload(u);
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
                        unit_stop_after_reload(u);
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

void unit_exec_ready(Unit *u, pid_t pid) {
        /* unit_spawn_next() already armed the phase timeout. A higher priority
         * notification may have extended it or completed the phase before EOF. */
        if (pid == u->running_pid && u->running_phase == PHASE_START &&
            u->phase == PHASE_MAIN && u->service_kind == SERVICE_EXEC)
                unit_start_post_or_running(u);
}

/* A handoff is limited to a live process in this service's private group.
 * Release the launcher's event source so it is reaped as an orphan. */
static void unit_notify_main_pid(Unit *u, const char *value) {
        pid_t pid;
        uint64_t ticks;

        if (parse_pid(value, &pid) < 0 || pid <= 1 || pid == u->main_pid ||
            u->main_pid <= 0 || u->control_pid > 0 || u->same_pgrp || u->main_pgid <= 1 ||
            !IN_SET(u->phase, PHASE_MAIN, PHASE_IDLE) || getpgid(pid) != u->main_pgid ||
            pid_is_alive(pid) <= 0)
                return;
        ticks = pid_starttime(pid);
        if (ticks == 0 || unit_watch_external_pid(u) < 0)
                return;
        u->child_source = sd_event_source_disable_unref(u->child_source);
        u->main_child_source = sd_event_source_disable_unref(u->main_child_source);
        u->exec_source = sd_event_source_disable_unref(u->exec_source);
        u->exec_fd = safe_close(u->exec_fd);
        u->main_exec_fd = safe_close(u->main_exec_fd);
        u->running_pid = 0;
        u->exec_main_pid = pid;
        unit_set_pid(u, &u->main_pid, pid);
        u->main_pid_starttime = ticks;
        u->main_pid_external = true;
        (void) unit_save_state(u);
        bus_unit_send_change(u);
}

void unit_notify(Unit *u, const char *key, const char *value) {
        if (streq(key, "MAINPID"))
                unit_notify_main_pid(u, value);
        else if (streq(key, "WATCHDOG") && streq(value, "1") && u->watchdog_usec > 0 &&
                 IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING)) {
                dual_timestamp_now(&u->watchdog_timestamp);
                unit_update_supervision(u);
        } else if (streq(key, "EXTEND_TIMEOUT_USEC")) {
                usec_t extension, timestamp = now(CLOCK_MONOTONIC);

                if (safe_atou64(value, &extension) < 0 || extension == 0)
                        return;

                usec_t until = usec_add(timestamp, extension);
                if (until == USEC_INFINITY)
                        return;

                if (u->timeout_source && u->phase != PHASE_AUTO_RESTART &&
                    u->deadline > timestamp && until > u->deadline &&
                    sd_event_source_set_time(u->timeout_source, until) >= 0) {
                        u->deadline = until;
                        (void) unit_save_state(u);
                }
                if (IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING) && u->main_pid > 0 &&
                    runtime_deadline(u) > timestamp && until > runtime_deadline(u)) {
                        u->runtime_extension = until;
                        unit_update_supervision(u);
                        (void) unit_save_state(u);
                }
        } else if (streq(key, "READY") && streq_ptr(value, "1")) {
                /* service_notify_message(): READY=1 completes the start
                 * regardless of the sender pid; NotifyAccess= already
                 * authorized it (a systemd-notify helper is not the main
                 * pid). */
                if (u->type == UNIT_SERVICE) {
                        if (u->phase == PHASE_MAIN && u->service_kind == SERVICE_NOTIFY)
                                unit_start_post_or_running(u);
                        else if (u->reload_requested && u->reload_begin > 0) {
                                if (u->reload_acknowledged)
                                        unit_finish_reload(u, "success");
                        } else if (u->active_state == UNIT_RELOADING && u->phase == PHASE_IDLE)
                                unit_enter_running(u);
                }
        } else if (streq(key, "STATUS"))
                unit_set_status(u, value);
        else if (streq(key, "RELOADING") && streq_ptr(value, "1") && u->active_state == UNIT_ACTIVE) {
                /* A spontaneous reload has already acknowledged its start. */
                u->reload_begin = now(CLOCK_MONOTONIC);
                u->reload_requested = u->reload_acknowledged = true;
                u->reload_result = NULL;
                unit_set_state(u, UNIT_RELOADING, "reload");
                if (unit_arm_timeout(u, u->timeout_start_usec) < 0)
                        unit_finish_reload(u, "resources");
        } else if (streq(key, "STOPPING") && streq_ptr(value, "1")) {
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
}
