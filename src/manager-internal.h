/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include "manager.h"

int socket_open_fds(Unit *u, Unit *adopted);
void socket_warn_changed_listeners(Unit *u);
void socket_watch_fds(Unit *u, bool enabled);
void socket_close_fds(Unit *u);
void socket_service_notify(Unit *service);
int unit_collect_socket_fds(Unit *u, int **ret_fds, char ***ret_names, size_t *ret_n);
int unit_start_socket(Unit *u);
int unit_prepare_directories(Unit *u);
void unit_release_directories(Unit *u);
int unit_child_handler(sd_event_source *s, const siginfo_t *si, void *userdata);
int unit_kill_group(Unit *u, int sig, Set *except);
int unit_kill_context(Unit *u, KillOperation k);
void unit_set_pid(Unit *u, pid_t *slot, pid_t pid);
void unit_update_supervision(Unit *u);
void unit_check_deadlines(Unit *u, usec_t timestamp);
int unit_arm_timeout(Unit *u, usec_t timeout);
int unit_begin_phase(Unit *u, CommandPhase phase);
int unit_restart_handler(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata);
void unit_enter_running(Unit *u);
void unit_stop_settle(Unit *u, bool success);
void unit_enter_stop_signal(Unit *u, KillOperation k, bool success);
void unit_enter_dead(Unit *u, bool success);
void unit_stop_after_exit(Unit *u);
void unit_abort_notify_reload(Unit *u);
void unit_finish_reload(Unit *u, const char *result);
int unit_watch_external_pid(Unit *u);
void unit_adopt_daemon(Unit *u, pid_t pid);
void unit_exec_ready(Unit *u, pid_t pid);
void unit_notify(Unit *u, const char *key, const char *value);
bool unit_trigger_allowed(Unit *u);
Unit* trigger_unit(Unit *u);
void trigger_service_notify(Unit *service);
void timer_consume_elapsed(Unit *u);
void timer_disarm(Unit *u);
int timer_arm(Unit *u);
int timer_setup_persistent(Unit *u);
void path_disarm(Unit *u);
int path_arm_full(Unit *u, bool check_level);
int path_arm(Unit *u);
int visit_order(Unit *u, Set *closure, bool stopping, Set **visiting, Set **done);
void unit_propagate_state(Unit *u);
int request_start_closure(Unit *root);
bool unit_is_busy(Unit *u);
int unit_poll_handler(sd_event_source *s, uint64_t usec _unused_, void *userdata);
uint64_t pid_starttime(pid_t pid);
void unit_set_status(Unit *u, const char *status);
void unit_clear_running_command(Unit *u);
void unit_mark_failed(Unit *u, const char *result);
int unit_start_now(Unit *u);
