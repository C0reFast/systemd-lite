/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "sd-bus.h"
#include "sd-event.h"

#include "calendarspec.h"
#include "hashmap.h"
#include "macro.h"
#include "ratelimit.h"
#include "rlimit-util.h"
#include "time-util.h"
#include "unit-def.h"

typedef struct Manager Manager;
typedef struct Unit Unit;
typedef struct Command Command;
typedef struct Dependency Dependency;
typedef struct Job Job;

typedef enum JobKind {
        JOB_START,
        JOB_STOP,
        JOB_RELOAD,
        JOB_RESTART,
        JOB_TRY_RESTART,
        JOB_RELOAD_OR_RESTART,
        JOB_RELOAD_OR_TRY_RESTART,
        _JOB_KIND_MAX,
        _JOB_KIND_INVALID = -EINVAL,
} JobKind;

struct Job {
        Manager *manager;
        Unit *unit;
        uint32_t id;
        JobKind kind;
        char *path;
        bool ignore_requirements, ignore_order, irreversible, isolate, triggering, fail_on_conflict;
        bool restart_start;
        bool start_after_stop;
        bool dispatched;
        bool finished;
        bool retained;
        const char *result;
        sd_event_source *timeout_source;
        Job *next;
        Job *queue_next, *queue_prev;
};

typedef enum ServiceKind {
        SERVICE_SIMPLE,
        SERVICE_EXEC,
        SERVICE_FORKING,
        SERVICE_NOTIFY,
        SERVICE_ONESHOT,
        SERVICE_DBUS,
        _SERVICE_KIND_MAX,
        _SERVICE_KIND_INVALID = -EINVAL,
} ServiceKind;

typedef enum RestartPolicy {
        RESTART_NO,
        RESTART_ON_SUCCESS,
        RESTART_ON_FAILURE,
        RESTART_ON_ABNORMAL,
        RESTART_ON_WATCHDOG,
        RESTART_ON_ABORT,
        RESTART_ALWAYS,
        _RESTART_POLICY_MAX,
        _RESTART_POLICY_INVALID = -EINVAL,
} RestartPolicy;

/* KillMode/KillWhom/KillOperation in the pinned src/core/kill.h and unit.h. */
typedef enum KillMode {
        KILL_CONTROL_GROUP,
        KILL_PROCESS,
        KILL_MIXED,
        KILL_NONE,
        _KILL_MODE_MAX,
        _KILL_MODE_INVALID = -EINVAL,
} KillMode;

typedef enum KillWhom {
        KILL_MAIN,
        KILL_CONTROL,
        KILL_ALL,
        KILL_MAIN_FAIL,
        KILL_CONTROL_FAIL,
        KILL_ALL_FAIL,
        _KILL_WHOM_MAX,
        _KILL_WHOM_INVALID = -EINVAL,
} KillWhom;

typedef enum KillOperation {
        KILL_WATCHDOG,
        KILL_TERMINATE,   /* stop: KillSignal= */
        KILL_RESTART,     /* restart: RestartKillSignal= (falls back to KillSignal=) */
        KILL_KILL,        /* timeout: FinalKillSignal= if SendSIGKILL= */
        _KILL_OPERATION_MAX,
        _KILL_OPERATION_INVALID = -EINVAL,
} KillOperation;

typedef enum CommandPhase {
        PHASE_CONDITION,
        PHASE_START_PRE,
        PHASE_START,
        PHASE_START_POST,
        PHASE_RELOAD,
        PHASE_STOP,
        PHASE_STOP_POST,
        _PHASE_MAX,
        _PHASE_INVALID = -EINVAL,
} CommandPhase;

struct Command {
        char *path;
        char **argv;
        bool ignore_failure;
        bool no_env_expand;
        pid_t pid;
        dual_timestamp started, exited;
        int code, status;
        Command *next;
};

typedef enum DependencyKind {
        DEP_REQUIRES,
        DEP_REQUISITE,
        DEP_ON_FAILURE,
        DEP_ON_SUCCESS,
        DEP_WANTS,
        DEP_CONFLICTS,
        DEP_BEFORE,
        DEP_AFTER,
        DEP_PART_OF,
        DEP_BINDS_TO,
        _DEP_MAX,
        _DEP_INVALID = -EINVAL,
} DependencyKind;

struct Dependency {
        DependencyKind kind;
        char *name;
        Dependency *next;
};

typedef enum UnitPhase {
        PHASE_IDLE,
        PHASE_CONTROL,
        PHASE_MAIN,
        PHASE_STOPPING,
        PHASE_AUTO_RESTART,
        _UNIT_PHASE_MAX,
        _UNIT_PHASE_INVALID = -EINVAL,
} UnitPhase;

typedef struct SocketLink {
        char *path;
        dev_t device;
        ino_t inode;
        struct SocketLink *next;
} SocketLink;

typedef struct SocketListen {
        SocketLink *links;
        char *kind;
        char *address;
        int fd;
        dev_t device;
        ino_t inode;
        sd_event_source *source;
        struct SocketListen *next;
} SocketListen;

typedef struct PathSpec {
        char *kind;
        char *path;
        bool satisfied;
        bool previous_exists;
        int target_wd;
        struct PathSpec *next;
} PathSpec;

typedef struct UnitCondition {
        char *kind;                  /* e.g. "ConditionPathExists" */
        char *argument;              /* specifier-expanded path */
        bool trigger;                /* negated ("|") conditions are triggers */
        bool negate;
        int result;
        struct UnitCondition *next;
} UnitCondition;

typedef struct TimerSpec {
        char *kind;
        char *value;
        usec_t usec;
        CalendarSpec *calendar;
        bool disabled;
        usec_t elapse;
        struct TimerSpec *next;
} TimerSpec;

typedef struct UnitFileChange {
        char *type;
        char *path;
        char *source;
} UnitFileChange;

typedef struct ExitFilter {
        bool status[256];
        bool signal[NSIG];
} ExitFilter;

struct Unit {
        sd_id128_t invocation_id;
        ExitFilter success_exit, prevent_exit, force_exit;
        bool notify_reload, reload_acknowledged;
        usec_t reload_begin;
        bool allow_isolate, ignore_on_isolate;
        Manager *manager;
        char *name;
        char *bus_path;
        UnitType type;
        UnitLoadState load_state;
        UnitActiveState active_state;
        char *substate;
        char *description;
        char *slice;
        char *fragment_path;
        char **dropin_paths;
        char **documentation;
        char **aliases;
        char **wanted_by;
        char **required_by;
        char **also;
        char *default_instance;
        char *load_error;
        char *result;
        const char *reload_result; /* static result strings */
        char *status_text;
        bool defer_state_save, state_dirty, state_save_failed;
        usec_t state_retry_at, supervision_fallback;
        bool remain_after_exit;
        /* KillContext (systemd.kill(5)); no cgroup, so control-group scope is
         * the service's process group plus a best-effort /proc descendant walk. */
        KillMode kill_mode;
        int kill_signal, reload_signal;
        int restart_kill_signal;
        int final_kill_signal;
        bool send_sigkill;
        bool send_sighup;
        bool same_pgrp;              /* SameProcessGroup=: skip setsid() */
        pid_t main_pgid;             /* process group of the spawned service,
                                      * kept after main exits so KillUnit all
                                      * can still reach orphaned members */
        bool refuse_manual_start;
        bool refuse_manual_stop;
        bool default_dependencies;
        usec_t config_timestamp;
        bool deferred_stop;
        bool notified_stop;
        bool natural_stop;
        usec_t deadline;
        uint64_t control_starttime;
        bool stop_requested;
        bool start_requested;
        bool start_dependency_failed;
        bool reload_requested;
        bool restart_after_stop;
        sd_event_source *socket_retry_source;
        bool socket_triggered;
        bool socket_bind_deferred;
        bool post_done;
        bool transient;              /* created via StartTransientUnit, no fragment on disk */
        bool collect_inactive_or_failed; /* CollectMode=inactive-or-failed */
        bool was_referenced;         /* a client held a Ref at some point */
        bool condition_failed;
        bool conditions_checked;
        bool condition_result, assert_result, stop_when_unneeded;
        char *failure_mode, *success_mode;
        Dependency *dependencies;
        Job *job;

        ServiceKind service_kind;
        RestartPolicy restart_policy;
        NotifyAccess notify_access;
        usec_t timeout_start_usec;
        usec_t timeout_stop_usec;
        usec_t restart_usec, restart_max_delay_usec;
        unsigned restart_steps;
        usec_t job_timeout_usec, runtime_max_usec, watchdog_usec;
        usec_t runtime_extension;
        int watchdog_signal;
        dual_timestamp watchdog_timestamp;
        sd_event_source *supervision_source;
        unsigned restart_burst;
        unsigned n_starts;
        usec_t restart_interval_usec;
        unsigned n_restarts;
        usec_t restart_window_start;
        char *pid_file;
        char *working_directory;
        bool working_directory_missing_ok;
        char **environment;
        char **environment_files;
        char **pass_environment;
        char **unset_environment;
        char **exec_search_path;
        char *user;
        char *group;
        char **supplementary_groups;
        mode_t file_creation_mask;
        int nice_level;
        struct rlimit *limits[_RLIMIT_MAX];
        bool soft_limit_set[_RLIMIT_MAX];
        char *bus_name;
        bool bus_name_owned;
        sd_bus_slot *bus_name_slot, *owner_query;
        sd_bus_track *refs;          /* Ref()/Unref()/AddRef clients (bus only) */
        char *standard_input, *standard_output, *standard_error;
        bool preserve_runtime, preserve_on_restart;
        char **runtime_directories, **created_directories;
        mode_t runtime_directory_mode;
        char **state_directories, **cache_directories, **logs_directories;
        mode_t state_directory_mode, cache_directory_mode, logs_directory_mode;
        char *socket_user, *socket_group;
        int connection_fd;
        bool connection_instance;
        char *connection_socket, *connection_source;
        /* StandardInput/Output/ErrorFileDescriptor (systemd-run --pipe/--pty):
         * client descriptors duplicated at StartTransientUnit time. */
        int stdin_fd;
        int stdout_fd;
        int stderr_fd;
        UnitCondition *conditions;
        char **sockets;
        bool sockets_set;
        Command *commands[_PHASE_MAX];
        Command *running_command;
        Command *executing_chain; /* Owns a phase's old configuration across daemon-reload. */
        bool main_ignore_failure;
        CommandPhase running_phase;
        CommandPhase pending_phase;
        UnitPhase phase;
        pid_t main_pid;
        pid_t exec_main_pid;
        pid_t control_pid;
        pid_t running_pid;
        bool main_pid_external;
        uint64_t main_pid_starttime; /* /proc stat field 22, pid-recycle guard */
        int exec_fd;
        int main_exec_fd;
        bool exec_handoff;
        int exit_code;
        int exit_status;
        usec_t start_timestamp;
        usec_t start_timestamp_monotonic;
        usec_t exit_timestamp;
        usec_t exit_timestamp_monotonic;
        dual_timestamp state_change;
        dual_timestamp active_enter;
        dual_timestamp active_exit;
        dual_timestamp inactive_enter;
        dual_timestamp inactive_exit;

        sd_event_source *child_source;
        sd_event_source *main_child_source;
        sd_event_source *timeout_source;
        sd_event_source *exec_source;
        sd_event_source *poll_source;

        SocketListen *listen;
        SocketListen *bound_before_reload;
        char *socket_service;
        Unit *activated_service;   /* socket -> service triggered on connect */
        bool accept;
        mode_t socket_mode;
        unsigned backlog;
        bool remove_on_stop;
        bool pass_credentials;
        char **symlinks;
        unsigned n_accepted;
        unsigned max_connections, max_connections_per_source, trigger_burst;
        usec_t trigger_interval;
        RateLimit trigger_limit;
        unsigned n_refused;

        TimerSpec *timers;
        char *timer_unit;
        char *timer_stamp_path;
        bool timer_persistent;
        bool timer_remain_after_elapse;
        usec_t timer_accuracy_usec;
        usec_t timer_random_usec;
        bool fixed_random_delay;
        usec_t next_elapse_real;
        usec_t next_elapse_monotonic;
        usec_t last_trigger_real;
        usec_t last_trigger_monotonic;
        usec_t activated_monotonic;
        sd_event_source *timer_source_real;
        sd_event_source *timer_source_monotonic;

        int path_inotify_fd;
        sd_event_source *path_source;

        PathSpec *paths;
        char *path_unit;
        bool path_make_directory;
        bool path_recheck;
        mode_t path_directory_mode;

        Unit *next;
};

#define JOURNAL_SOCKET_PATH "/run/systemd/journal/socket"

struct Manager {
        sd_event *event;
        Unit *units;
        Hashmap *units_by_name, *units_by_pid, *jobs_by_id;
        Job *jobs;
        char **unit_paths;
        char *runtime_root;
        char *state_path;
        char *default_target;
        bool user_mode;
        bool test_mode;
        bool strict_environment;
        mode_t default_umask;
        struct rlimit inherited_nofile;
        bool raised_nofile;
        bool starting;
        bool shutting_down;
        bool dispatching;
        unsigned n_jobs;
        uint32_t next_job_id;
        uint64_t next_connection_id;
        Job *job_queue;
        char **environment;          /* manager environment block (SetEnvironment) */
        usec_t startup_timestamp;
        usec_t startup_monotonic, boot_monotonic;
        sd_event_source *journal_drain;
        int notify_fd;
        sd_event_source *notify_source;
        struct BusContext *bus;
};

int manager_new(bool user_mode, bool test_mode, char **unit_paths, Manager **ret);
Manager* manager_free(Manager *m);
Unit* manager_get_unit(Manager *m, const char *name);
Unit* manager_load_unit(Manager *m, const char *name);
int manager_reload(Manager *m);
int manager_start_unit(Manager *m, Unit *u, bool wait);
int manager_stop_unit(Manager *m, Unit *u, bool wait);
int manager_restart_unit(Manager *m, Unit *u, bool wait);
int manager_reload_unit(Manager *m, Unit *u, bool wait);
int manager_run_pending(Manager *m);
int unit_check_job(Unit *u, JobKind kind, const char *mode);
int manager_apply_job(Manager *m, Unit *u, JobKind kind);
void manager_queue_job(Manager *m, Job *j);
void manager_dispatch_jobs(Manager *m);
void manager_request_shutdown(Manager *m);
void unit_set_state(Unit *u, UnitActiveState active, const char *substate);
void unit_resume_triggers(Unit *u);
void unit_set_result(Unit *u, const char *result);
void unit_start_post_or_running(Unit *u);
int unit_stop_now(Unit *u);
int unit_spawn(Unit *u, Command *command, CommandPhase phase, bool main_process);
void unit_child_exited(Unit *u, pid_t pid, int code, int status);
int unit_add_dependency(Unit *u, DependencyKind kind, const char *name);
const char* service_kind_to_string(ServiceKind kind);
const char* kill_mode_to_string(KillMode mode);
KillMode kill_mode_from_string(const char *s);
KillWhom kill_whom_from_string(const char *s);
int unit_kill(Unit *u, KillWhom whom, int signo, sd_bus_error *error);
const char* restart_policy_to_string(RestartPolicy policy);
char** unit_dependencies(Unit *u, DependencyKind kind);
int unit_file_state(Unit *u, char **ret);
int unit_name_printf(Unit *u, const char *format, char **ret);
int unit_specifier_printf(Unit *u, const char *format, size_t max_length, char **ret);
#define SL_PROPERTIES_HEADER "# Generated by systemd-lite SetUnitProperties\n[Service]\n"
#define SL_PROPERTIES_FILE "90-systemd-lite-properties.conf"
char* manager_unit_config_path(Manager *m, bool runtime);
int manager_install_unit_files(
                Manager *m,
                const char *method,
                char **files,
                bool runtime,
                bool force,
                bool *ret_install_info,
                UnitFileChange **ret_changes,
                size_t *ret_n);
int manager_disable_unit_files(
                Manager *m,
                char **files,
                bool runtime,
                bool *ret_install_info,
                UnitFileChange **ret_changes,
                size_t *ret_n);
UnitFileChange* unit_file_changes_free(UnitFileChange *changes, size_t n);
int manager_restore_state(Manager *m);
int manager_coldplug(Manager *m);
int manager_run_daemon(Manager *m);
int manager_setup_notify(Manager *m);
bool manager_has_pending_work(Manager *m);
DEFINE_TRIVIAL_CLEANUP_FUNC(Manager*, manager_free);
int unit_load(Unit *u);
int unit_load_path(Unit *u, const char *path);
char* find_default_target(Manager *m);
Job* job_new(Manager *m, Unit *u, JobKind kind);
Job* job_free(Job *j);
void job_install(Job *j);
void job_set_mode(Job *j, const char *mode);
Job* manager_enqueue_job(Manager *m, Unit *u, JobKind kind);
void manager_finish_job(Manager *m, Unit *u, const char *result);
const char* job_kind_to_string(JobKind kind);
int bus_context_new(Manager *m);
void manager_clear_bus(Manager *m);
void bus_unit_send_change(Unit *u);
void bus_job_removed(Manager *m, Job *j);
void bus_job_new(Manager *m, Job *j);
int bus_unit_watch_name(Unit *u);
void bus_unit_unwatch_name(Unit *u);
void manager_jobs_gc(Manager *m);
void manager_gc_units(Manager *m);
int manager_environment_modify(Manager *m, char **minus, char **plus);
Unit* unit_new(Manager *m, const char *name);
Unit* unit_free(Unit *u);
Command* command_free(Command *c);
unsigned socket_connection_count(Unit *u);
SocketListen* socket_listen_free(SocketListen *s);
PathSpec* path_spec_free(PathSpec *p);
TimerSpec* timer_spec_free(TimerSpec *t);
void unit_reset_config(Unit *u);
int unit_make_transient(Unit *u);
int unit_validate_settings(Unit *u);
bool unit_needs_reload(Unit *u);
usec_t unit_restart_delay(Unit *u);
int unit_save_state(Unit *u);
bool job_is_waiting(Job *j);
int unit_set_bad_setting(Unit *u, const char *message);
void bus_unit_removed(Unit *u);
unsigned bus_unit_ref_count(Unit *u);
