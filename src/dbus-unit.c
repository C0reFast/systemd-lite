/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* D-Bus compatibility layer: org.freedesktop.systemd1 on the private socket
 * (and, when available, on the container's system bus). Signatures follow
 * vendor/systemd/man/org.freedesktop.systemd1.xml. */

#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <unistd.h>

#include "alloc-util.h"
#include "bus-common-errors.h"
#include "bus-internal.h"
#include "bus-label.h"
#include "cgroup-util.h"
#include "env-file.h"
#include "env-util.h"
#include "fileio.h"
#include "format-util.h"
#include "log.h"
#include "parse-util.h"
#include "path-util.h"
#include "process-util.h"
#include "set.h"
#include "signal-util.h"
#include "socket-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "user-util-lite.h"
#include "user-util.h"
#include "dbus-internal.h"

/* --- helpers --------------------------------------------------------------- */

int append_strv(sd_bus_message *m, char *const *l) {
        return sd_bus_message_append_strv(m, (char**) l);
}

static int append_empty_strv(sd_bus_message *m) {
        return sd_bus_message_append_strv(m, NULL);
}

#define PROP_GETTER(name, expr)                                                 \
        static int name(                                                        \
                        sd_bus *bus _unused_,                                   \
                        const char *path _unused_,                              \
                        const char *interface _unused_,                         \
                        const char *property _unused_,                          \
                        sd_bus_message *reply,                                  \
                        void *userdata,                                         \
                        sd_bus_error *error _unused_) {                         \
                                                                                \
                Unit *u = ASSERT_PTR(userdata);                                 \
                                                                                \
                return sd_bus_message_append(reply, "s", (expr) ?: "");         \
        }

PROP_GETTER(unit_prop_id, u->name)
PROP_GETTER(unit_prop_description, u->description ?: u->name)
PROP_GETTER(unit_prop_load_state, unit_load_state_to_string(u->load_state))
PROP_GETTER(unit_prop_active_state, unit_active_state_to_string(u->active_state))
PROP_GETTER(unit_prop_sub_state, u->substate)
PROP_GETTER(unit_prop_fragment_path, u->fragment_path)
PROP_GETTER(unit_prop_result, u->result)
PROP_GETTER(unit_prop_reload_result, u->reload_result ?: "success")
PROP_GETTER(unit_prop_status_text, u->status_text)
PROP_GETTER(unit_prop_pid_file, u->pid_file)
PROP_GETTER(unit_prop_working_directory, u->working_directory)
PROP_GETTER(unit_prop_type, u->notify_reload ? "notify-reload" : service_kind_to_string(u->service_kind))
PROP_GETTER(unit_prop_restart, restart_policy_to_string(u->restart_policy))
PROP_GETTER(unit_prop_kill_mode, kill_mode_to_string(u->kill_mode))
PROP_GETTER(unit_prop_user, u->user)
PROP_GETTER(unit_prop_socket_user, u->socket_user)
PROP_GETTER(unit_prop_socket_group, u->socket_group)
PROP_GETTER(unit_prop_group, u->group)
PROP_GETTER(unit_prop_notify_access, notify_access_to_string(u->notify_access))

static int unit_prop_strv(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        char *const *l = NULL;

        if (streq(property, "SliceOf")) {
                _cleanup_strv_free_ char **members = NULL;

                if (u->type == UNIT_SLICE)
                        for (Unit *other = u->manager->units; other; other = other->next)
                                if (streq_ptr(other->slice, u->name) && strv_extend(&members, other->name) < 0)
                                        return -ENOMEM;
                return append_strv(reply, members);
        }
        if (streq(property, "PassEnvironment"))
                l = u->pass_environment;
        else if (streq(property, "UnsetEnvironment"))
                l = u->unset_environment;
        else if (streq(property, "Symlinks"))
                l = u->symlinks;
        return append_strv(reply, l);
}

static int unit_prop_refs(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **refs = NULL;

        for (const char *n = sd_bus_track_first(u->refs); n; n = sd_bus_track_next(u->refs))
                if (strv_extend(&refs, n) < 0)
                        return -ENOMEM;
        return append_strv(reply, refs);
}

static int unit_prop_unit_file_state(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *state = NULL;

        (void) unit_file_state(u, &state);
        return sd_bus_message_append(reply, "s", state ?: "");
}

static int unit_prop_names(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "as", 1, u->name);
}

static int unit_prop_load_error(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);

        switch (u->load_state) {
        case UNIT_LOADED:
                return sd_bus_message_append(reply, "(ss)", NULL, NULL);
        case UNIT_NOT_FOUND:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_NO_SUCH_UNIT, "Unit not found.");
        case UNIT_MASKED:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_UNIT_MASKED, "Unit is masked.");
        case UNIT_BAD_SETTING:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_BAD_UNIT_SETTING,
                                             u->load_error ?: "Bad unit setting.");
        case UNIT_ERROR:
                return sd_bus_message_append(reply, "(ss)", SD_BUS_ERROR_FAILED,
                                             u->load_error ?: "Unit failed to load.");
        default:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_NO_SUCH_UNIT,
                                             u->load_error ?: "Unit failed to load.");
        }
}

/* bus_unit_validate_load_state() in the pinned src/core/dbus-unit.c: the
 * documented error name per load state, so clients (and dbus-broker) see
 * "is masked" instead of "not found" for a /dev/null mask. */
int unit_validate_load_state(Unit *u, sd_bus_error *error) {
        switch (u->load_state) {
        case UNIT_LOADED:
                return 0;
        case UNIT_NOT_FOUND:
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not found.", u->name);
        case UNIT_BAD_SETTING:
                return sd_bus_error_setf(error, BUS_ERROR_BAD_UNIT_SETTING,
                                         "Unit %s has a bad unit file setting.", u->name);
        case UNIT_ERROR:
                return sd_bus_error_set_errnof(error, u->load_error ? EIO : 0,
                                               "Unit %s failed to load properly, please adjust/correct and reload service manager: %s",
                                               u->name, strempty(u->load_error));
        case UNIT_MASKED:
                return sd_bus_error_setf(error, BUS_ERROR_UNIT_MASKED, "Unit %s is masked.", u->name);
        default:
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unexpected load state of unit %s", u->name);
        }
}

static int unit_prop_job(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        Job *j = u->job;

        return sd_bus_message_append(reply, "(uo)",
                                     j && !j->finished ? j->id : 0,
                                     j && !j->finished ? j->path : "/");
}

static int unit_prop_invocation_id(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);

        if (streq(property, "InvocationID") && !sd_id128_is_null(u->invocation_id))
                return sd_bus_message_append_array(reply, 'y', u->invocation_id.bytes, sizeof(sd_id128_t));
        return sd_bus_message_append(reply, "ay", 0);
}

static int unit_prop_conditions(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r = sd_bus_message_open_container(reply, 'a', "(sbbsi)");
        if (r < 0)
                return r;
        for (UnitCondition *c = u->conditions; c; c = c->next) {
                if (!!startswith(c->kind, "Assert") != streq(property, "Asserts"))
                        continue;
                r = sd_bus_message_append(reply, "(sbbsi)", c->kind, c->trigger, c->negate, c->argument, c->result);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_empty_activation_details(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_open_container(reply, 'a', "(ss)") ?:
               sd_bus_message_close_container(reply);
}

static int unit_prop_empty_triples(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_open_container(reply, 'a', "(sst)") ?:
               sd_bus_message_close_container(reply);
}

static int unit_prop_x(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "x", INT64_C(-1));
}

static DependencyKind dependency_kind_from_property(const char *property) {
        static const struct {
                const char *name;
                DependencyKind kind;
        } table[] = {
                { "Requires", DEP_REQUIRES },
                { "Requisite", DEP_REQUISITE },
                { "OnFailure", DEP_ON_FAILURE },
                { "OnSuccess", DEP_ON_SUCCESS },
                { "Wants", DEP_WANTS },
                { "BindsTo", DEP_BINDS_TO },
                { "PartOf", DEP_PART_OF },
                { "Conflicts", DEP_CONFLICTS },
                { "Before", DEP_BEFORE },
                { "After", DEP_AFTER },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq(property, table[i].name))
                        return table[i].kind;
        return _DEP_INVALID;
}

static const char* unit_trigger_name(Unit *u) {
        const char *name;

        switch (u->type) {
        case UNIT_SOCKET:
                name = u->socket_service;
                break;
        case UNIT_TIMER:
                name = u->timer_unit;
                break;
        case UNIT_PATH:
                name = u->path_unit;
                break;
        default:
                return NULL;
        }

        Unit *target = name ? manager_get_unit(u->manager, name) : NULL;
        return target ? target->name : name;
}

static int unit_prop_dependencies(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        DependencyKind k = dependency_kind_from_property(property);
        _cleanup_strv_free_ char **deps = NULL;
        int r;

        if (k >= 0)
                deps = unit_dependencies(u, k);
        if (STR_IN_SET(property, "Before", "After", "ConsistsOf", "RequiredBy", "WantedBy", "BoundBy", "ConflictedBy",
                            "UpheldBy", "RequisiteOf", "OnFailureOf", "OnSuccessOf",
                            "ReloadPropagatedFrom", "StopPropagatedFrom")) {
                /* inverse dependencies */
                static const struct {
                        const char *name;
                        DependencyKind kind;
                } inverse[] = {
                        { "Before", DEP_AFTER },
                        { "After", DEP_BEFORE },
                        { "ConsistsOf", DEP_PART_OF },
                        { "RequiredBy", DEP_REQUIRES },
                        { "WantedBy", DEP_WANTS },
                        { "BoundBy", DEP_BINDS_TO },
                        { "ConflictedBy", DEP_CONFLICTS },
                        { "RequisiteOf", DEP_REQUISITE },
                        { "OnFailureOf", DEP_ON_FAILURE },
                        { "OnSuccessOf", DEP_ON_SUCCESS },
                        { "ReloadPropagatedFrom", DEP_PART_OF },
                        { "StopPropagatedFrom", DEP_PART_OF },
                };
                for (size_t i = 0; i < ELEMENTSOF(inverse); i++)
                        if (streq(property, inverse[i].name)) {
                                for (Unit *other = u->manager->units; other; other = other->next)
                                        for (Dependency *d = other->dependencies; d; d = d->next)
                                                if (d->kind == inverse[i].kind && manager_get_unit(u->manager, d->name) == u) {
                                                        if (!strv_contains(deps, other->name) && strv_extend(&deps, other->name) < 0)
                                                                return -ENOMEM;
                                                        break;
                                                }
                                break;
                        }
        } else if (streq(property, "Triggers")) {
                const char *name = unit_trigger_name(u);
                if (name && strv_extend(&deps, name) < 0)
                        return -ENOMEM;
        } else if (streq(property, "TriggeredBy")) {
                for (Unit *other = u->manager->units; other; other = other->next)
                        if (streq_ptr(unit_trigger_name(other), u->name) && strv_extend(&deps, other->name) < 0)
                                return -ENOMEM;
        }

        r = append_strv(reply, deps);
        return r;
}

static int unit_prop_timestamp(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        const dual_timestamp *ts;

        if (startswith(property, "ActiveEnterTimestamp"))
                ts = &u->active_enter;
        else if (startswith(property, "InactiveEnterTimestamp"))
                ts = &u->inactive_enter;
        else if (startswith(property, "InactiveExitTimestamp"))
                ts = &u->inactive_exit;
        else if (startswith(property, "ActiveExitTimestamp"))
                ts = &u->active_exit;
        else
                ts = &u->state_change;
        return sd_bus_message_append(reply, "t", endswith(property, "Monotonic") ? ts->monotonic : ts->realtime);
}

static int unit_prop_can(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        bool b;

        if (STR_IN_SET(property, "CanIsolate", "AllowIsolate"))
                b = u->allow_isolate;
        else if (streq(property, "IgnoreOnIsolate"))
                b = u->ignore_on_isolate;
        else if (streq(property, "CanStart"))
                b = u->load_state == UNIT_LOADED && !u->refuse_manual_start;
        else if (streq(property, "CanStop"))
                b = (u->load_state == UNIT_LOADED || u->active_state != UNIT_INACTIVE) && !u->refuse_manual_stop;
        else if (streq(property, "CanReload"))
                b = u->load_state == UNIT_LOADED && (u->notify_reload || u->commands[PHASE_RELOAD]);
        else
                b = false;
        return sd_bus_message_append(reply, "b", b);
}

static int unit_prop_bool(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        bool b = false;

        if (streq(property, "RemainAfterExit"))
                b = u->remain_after_exit;
        else if (streq(property, "RefuseManualStart"))
                b = u->refuse_manual_start;
        else if (streq(property, "RefuseManualStop"))
                b = u->refuse_manual_stop;
        else if (streq(property, "DefaultDependencies"))
                b = u->default_dependencies;
        else if (streq(property, "NeedDaemonReload"))
                b = unit_needs_reload(u);
        else if (streq(property, "ConditionResult") || streq(property, "AssertResult"))
                b = streq(property, "AssertResult") ? u->assert_result : u->condition_result;
        else if (streq(property, "StopWhenUnneeded"))
                b = u->stop_when_unneeded;
        else if (streq(property, "GuessMainPID"))
                b = true;
        else if (streq(property, "FixedRandomDelay"))
                b = u->fixed_random_delay;
        else if (streq(property, "Accept"))
                b = u->accept;
        else if (streq(property, "PassCredentials"))
                b = u->pass_credentials;
        else if (streq(property, "RemoveOnStop"))
                b = u->remove_on_stop;
        else if (streq(property, "Writable"))
                b = false;
        else if (streq(property, "Persistent"))
                b = u->timer_persistent;
        else if (streq(property, "RemainAfterElapse"))
                b = u->timer_remain_after_elapse;
        else if (streq(property, "MakeDirectory"))
                b = u->path_make_directory;
        else if (streq(property, "Transient"))
                b = u->transient;
        else if (streq(property, "SendSIGKILL"))
                b = u->send_sigkill;
        else if (streq(property, "SendSIGHUP"))
                b = u->send_sighup;
        else if (streq(property, "SameProcessGroup"))
                b = u->same_pgrp;
        return sd_bus_message_append(reply, "b", b);
}

static int unit_prop_u(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        uint32_t v = 0;

        if (streq(property, "ExecMainPID"))
                v = u->exec_main_pid;
        else if (streq(property, "MainPID"))
                v = u->main_pid > 0 ? (uint32_t) u->main_pid : 0;
        else if (streq(property, "ControlPID"))
                v = u->control_pid > 0 ? (uint32_t) u->control_pid : 0;
        else if (streq(property, "RestartSteps"))
                v = u->restart_steps;
        else if (streq(property, "NRestarts"))
                v = u->n_restarts;
        else if (streq(property, "StartLimitBurst"))
                v = u->restart_burst;
        else if (streq(property, "Backlog"))
                v = u->backlog;
        else if (streq(property, "SocketMode"))
                v = u->socket_mode;
        else if (streq(property, "DirectoryMode"))
                v = u->type == UNIT_PATH ? u->path_directory_mode : 0755;
        else if (streq(property, "NAccepted"))
                v = u->n_accepted;
        else if (streq(property, "NConnections"))
                v = socket_connection_count(u);
        else if (streq(property, "NRefused"))
                v = u->n_refused;
        else if (streq(property, "MaxConnectionsPerSource"))
                v = u->max_connections_per_source;
        else if (streq(property, "MaxConnections"))
                v = u->max_connections;
        else if (streq(property, "TriggerLimitBurst"))
                v = u->trigger_burst;
        else if (streq(property, "PollLimitBurst"))
                v = 150;
        else if (STR_IN_SET(property, "UID", "GID"))
                v = UID_INVALID;
        return sd_bus_message_append(reply, "u", v);
}

/* property_get_uid()/property_get_gid() in the pinned src/core/dbus-service.c:
 * the configured User=/Group= resolved through passwd, UINT32_MAX if unset. */
static int unit_prop_identity_u(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        uint32_t v = UID_INVALID;
        const char *name = streq(property, "UID") ? u->user : u->group;

        if (!isempty(name)) {
                uid_t uid;
                if (parse_uid(name, &uid) >= 0)
                        v = uid;
                else if (streq(property, "UID")) {
                        _cleanup_free_ struct passwd *pw = NULL;
                        (void) lite_getpwnam(name, &pw);
                        if (pw)
                                v = pw->pw_uid;
                } else {
                        _cleanup_free_ struct group *gr = NULL;
                        (void) lite_getgrnam(name, &gr);
                        if (gr)
                                v = gr->gr_gid;
                }
        }
        return sd_bus_message_append(reply, "u", v);
}

static int unit_prop_i(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int32_t v = 0;

        if (streq(property, "ExecMainCode"))
                v = u->exit_code;
        else if (streq(property, "ExecMainStatus"))
                v = u->exit_status;
        else if (streq(property, "ReloadSignal"))
                v = u->reload_signal;
        else if (streq(property, "KillSignal"))
                v = u->kill_signal;
        else if (streq(property, "RestartKillSignal"))
                v = u->restart_kill_signal > 0 ? u->restart_kill_signal : u->kill_signal;
        else if (streq(property, "FinalKillSignal"))
                v = u->final_kill_signal;
        else if (streq(property, "WatchdogSignal"))
                v = u->watchdog_signal;
        else if (streq(property, "SocketProtocol"))
                v = 0;
        else if (streq(property, "Priority") || streq(property, "IPTOS") || streq(property, "IPTTL") ||
                 streq(property, "Mark"))
                v = -1;
        return sd_bus_message_append(reply, "i", v);
}

static int unit_prop_t(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        uint64_t v = 0;

        if (streq(property, "TimeoutStartUSec"))
                v = u->timeout_start_usec;
        else if (streq(property, "TimeoutStopUSec") || streq(property, "TimeoutAbortUSec"))
                v = u->timeout_stop_usec;
        else if (streq(property, "RestartUSecNext"))
                v = unit_restart_delay(u);
        else if (streq(property, "RestartMaxDelayUSec"))
                v = u->restart_max_delay_usec;
        else if (streq(property, "RuntimeMaxUSec"))
                v = u->runtime_max_usec;
        else if (streq(property, "JobTimeoutUSec"))
                v = u->job_timeout_usec;
        else if (streq(property, "WatchdogUSec"))
                v = u->watchdog_usec;
        else if (streq(property, "WatchdogTimestamp"))
                v = u->watchdog_timestamp.realtime;
        else if (streq(property, "WatchdogTimestampMonotonic"))
                v = u->watchdog_timestamp.monotonic;
        else if (streq(property, "RestartUSec"))
                v = u->restart_usec;
        else if (streq(property, "StartLimitIntervalUSec"))
                v = u->restart_interval_usec;
        else if (streq(property, "ExecMainStartTimestamp"))
                v = u->start_timestamp;
        else if (streq(property, "ExecMainStartTimestampMonotonic"))
                v = u->start_timestamp_monotonic;
        else if (streq(property, "ExecMainExitTimestamp"))
                v = u->exit_timestamp;
        else if (streq(property, "ExecMainExitTimestampMonotonic"))
                v = u->exit_timestamp_monotonic;
        else if (STR_IN_SET(property, "RuntimeRandomizedExtraUSec", "ExecMainHandoffTimestamp",
                            "ExecMainHandoffTimestampMonotonic", "ConditionTimestamp",
                            "ConditionTimestampMonotonic", "AssertTimestamp", "AssertTimestampMonotonic",
                            "JobRunningTimeoutUSec", "TimeoutUSec",
                            "KeepAliveTimeUSec", "KeepAliveIntervalUSec", "DeferAcceptUSec",
                            "PollLimitIntervalUSec", "DeferTriggerUSec"))
                v = 0;
        else if (streq(property, "TriggerLimitIntervalUSec"))
                v = u->trigger_interval;
        else if (streq(property, "NextElapseUSecRealtime"))
                v = u->next_elapse_real ?: UINT64_MAX;
        else if (streq(property, "NextElapseUSecMonotonic"))
                v = u->next_elapse_monotonic ?: UINT64_MAX;
        else if (streq(property, "LastTriggerUSec"))
                v = u->last_trigger_real;
        else if (streq(property, "LastTriggerUSecMonotonic"))
                v = u->last_trigger_monotonic;
        else if (streq(property, "AccuracyUSec"))
                v = u->timer_accuracy_usec;
        else if (streq(property, "RandomizedDelayUSec"))
                v = u->timer_random_usec;
        else if (STR_IN_SET(property, "MemoryCurrent", "MemoryPeak", "MemorySwapCurrent",
                            "MemorySwapPeak", "MemoryZSwapCurrent", "MemoryAvailable",
                            "TasksCurrent", "CPUUsageNSec", "IPIngressBytes", "IPIngressPackets",
                            "IPEgressBytes", "IPEgressPackets", "IOReadBytes", "IOReadOperations",
                            "IOWriteBytes", "IOWriteOperations", "EffectiveMemoryMax",
                            "EffectiveMemoryHigh", "EffectiveTasksMax", "ControlGroupId",
                            "MemoryMin", "MemoryLow", "MemoryHigh", "MemoryMax", "MemorySwapMax",
                            "MemoryZSwapMax", "MemoryLimit", "StartupMemoryLow", "StartupMemoryHigh",
                            "StartupMemoryMax", "StartupMemorySwapMax", "StartupMemoryZSwapMax",
                            "DefaultMemoryMin", "DefaultMemoryLow", "DefaultStartupMemoryLow",
                            "TasksMax", "ReceiveBuffer", "SendBuffer", "FixedRandomDelay"))
                v = UINT64_MAX;
        return sd_bus_message_append(reply, "t", v);
}

static int unit_prop_documentation(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return append_strv(reply, u->documentation);
}

static int unit_prop_dropins(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return append_strv(reply, u->dropin_paths);
}

/* Synthetic paths for clients. No cgroup is created or modified. */
static int unit_logical_path(Unit *u, char **ret) {
        _cleanup_free_ char *parent = NULL;
        int r;

        r = cg_slice_to_path(u->type == UNIT_SLICE ? u->name : u->slice ?: "-.slice", &parent);
        if (r < 0)
                return r;
        *ret = path_join("/", parent, u->type == UNIT_SLICE ? NULL : u->name);
        return *ret ? 0 : -ENOMEM;
}

static int unit_prop_control_group(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *cg = NULL;

        int r = unit_logical_path(u, &cg);
        if (r < 0)
                return r;
        return sd_bus_message_append(reply, "s", cg);
}

CommandPhase exec_phase_from_property(const char *property) {
        static const struct {
                const char *name;
                CommandPhase phase;
        } table[] = {
                { "ExecCondition", PHASE_CONDITION },
                { "ExecStartPre", PHASE_START_PRE },
                { "ExecStart", PHASE_START },
                { "ExecStartPost", PHASE_START_POST },
                { "ExecReload", PHASE_RELOAD },
                { "ExecStop", PHASE_STOP },
                { "ExecStopPost", PHASE_STOP_POST },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq(property, table[i].name) ||
                    (endswith(property, "Ex") && startswith(property, table[i].name) &&
                     streq(property + strlen(table[i].name), "Ex")))
                        return table[i].phase;
        return _PHASE_INVALID;
}

static int unit_prop_listen(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(ss)");
        if (r < 0)
                return r;
        for (SocketListen *s = u->listen; s; s = s->next) {
                r = sd_bus_message_append(reply, "(ss)", s->kind, s->address);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_empty_as(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return append_empty_strv(reply);
}

PROP_GETTER(unit_prop_timer_unit, u->timer_unit)
PROP_GETTER(unit_prop_path_unit, u->path_unit)

static int unit_prop_timers_monotonic(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(stt)");
        if (r < 0)
                return r;
        for (TimerSpec *t = u->timers; t; t = t->next) {
                if (t->calendar)
                        continue;
                const char *suffix = endswith(t->kind, "Sec");
                _cleanup_free_ char *name = suffix ? strndup(t->kind, suffix - t->kind) : NULL;
                if (!name || !strextend(&name, "USec"))
                        return -ENOMEM;
                r = sd_bus_message_append(reply, "(stt)", name, t->usec, t->elapse);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_timers_calendar(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(sst)");
        if (r < 0)
                return r;
        for (TimerSpec *t = u->timers; t; t = t->next) {
                if (!t->calendar)
                        continue;
                r = sd_bus_message_append(reply, "(sst)", t->kind, t->value, t->elapse);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_paths(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(ss)");
        if (r < 0)
                return r;
        for (PathSpec *p = u->paths; p; p = p->next) {
                r = sd_bus_message_append(reply, "(ss)", p->kind, p->path);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_empty_s(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "s", "");
}

static int unit_prop_const_s(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        const char *v = "";
        if (streq(property, "FreezerState"))
                v = "running";
        else if (streq(property, "UnitFilePreset"))
                v = "disabled";
        else if (streq(property, "CollectMode")) {
                Unit *u = ASSERT_PTR(userdata);
                v = u->collect_inactive_or_failed ? "inactive-or-failed" : "inactive";
        } else if (streq(property, "OnSuccessJobMode") || streq(property, "OnFailureJobMode")) {
                Unit *u = ASSERT_PTR(userdata);
                v = (streq(property, "OnFailureJobMode") ? u->failure_mode : u->success_mode) ?: "replace";
        } else if (streq(property, "JobTimeoutAction"))
                v = "none";
        else if (streq(property, "StartLimitAction") || streq(property, "FailureAction") ||
                 streq(property, "SuccessAction"))
                v = "none";
        else if (streq(property, "ExitType"))
                v = "main";
        else if (streq(property, "RestartMode"))
                v = "normal";
        else if (streq(property, "TimeoutStartFailureMode") || streq(property, "TimeoutStopFailureMode"))
                v = "terminate";
        else if (streq(property, "FileDescriptorStorePreserve"))
                v = "no";
        else if (streq(property, "OOMPolicy"))
                v = "stop";
        else if (streq(property, "BindIPv6Only"))
                v = "default";
        else if (streq(property, "Timestamping"))
                v = "off";
        else if (streq(property, "ReloadResult"))
                v = ((Unit*) userdata)->reload_result ?: "success";
        else if (streq(property, "Result") ||
                 streq(property, "CleanResult") || streq(property, "LiveMountResult")) {
                Unit *u = ASSERT_PTR(userdata);
                v = u->result ?: "success";
        } else if (streq(property, "Slice"))
                v = strempty(((Unit*) userdata)->slice);
        return sd_bus_message_append(reply, "s", v);
}

static int unit_prop_bus_name(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "s", strempty(u->bus_name));
}

/* --- unit methods ----------------------------------------------------------- */

static int unit_find(
                sd_bus *bus _unused_,
                const char *path,
                const char *interface _unused_,
                void *userdata,
                void **found,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        _cleanup_free_ char *name = NULL;
        Unit *u;
        int r;

        r = unit_name_from_dbus_path(path, &name);
        if (r < 0)
                return 0;
        /* find_unit() in the pinned src/core/dbus.c always loads through
         * manager_load_unit_from_dbus_path(): a name without a fragment is a
         * not-found stub whose properties (LoadState/LoadError) are readable. */
        u = manager_load_unit(m, name);
        if (!u)
                return 0;
        *found = u;
        return 1;
}

/* Type-specific interfaces only answer for units of that type, mirroring
 * bus_unit_interface_find() in the vendored src/core/dbus.c. */
static int unit_find_service(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_SERVICE) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_target_or_slice(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != (streq(interface, "org.freedesktop.systemd1.Slice") ? UNIT_SLICE : UNIT_TARGET)) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_socket(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_SOCKET) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_timer(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_TIMER) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_path(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_PATH) {
                *found = NULL;
                return 0;
        }
        return 1;
}

int unit_method_start_generic(
                sd_bus_message *message,
                Unit *u,
                JobKind kind,
                sd_bus_error *error) {

        const char *mode;
        Job *j;
        int r;

        r = sd_bus_message_read(message, "s", &mode);
        if (r < 0)
                return r;
        if (!STR_IN_SET(mode, "replace", "fail", "replace-irreversibly", "isolate",
                        "ignore-dependencies", "ignore-requirements", "triggering"))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Job mode %s is invalid.", mode);

        if (IN_SET(kind, JOB_RELOAD_OR_RESTART, JOB_RELOAD_OR_TRY_RESTART)) {
                if (u->active_state == UNIT_ACTIVE && (u->notify_reload || u->commands[PHASE_RELOAD]))
                        kind = JOB_RELOAD;
                else
                        kind = kind == JOB_RELOAD_OR_RESTART ? JOB_RESTART : JOB_TRY_RESTART;
        }

        /* bus_unit_queue_job_one(): stopping an unloaded unit is NoSuchUnit;
         * every other job validates the load state (UnitMasked etc.). */
        if (kind == JOB_STOP && u->load_state != UNIT_LOADED && u->active_state == UNIT_INACTIVE)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", u->name);
        if (kind != JOB_STOP) {
                r = unit_validate_load_state(u, error);
                if (r < 0)
                        return r;
        }
        /* unit_job_is_applicable() in the pinned src/core/unit.c: reload
         * requires ExecReload=; the client must get an immediate error
         * instead of a job that can never complete. */
        if (kind == JOB_RELOAD && !u->notify_reload && !u->commands[PHASE_RELOAD])
                return sd_bus_error_setf(error, BUS_ERROR_JOB_TYPE_NOT_APPLICABLE,
                                         "Job type reload is not applicable for unit %s.", u->name);
        if ((kind == JOB_START && u->refuse_manual_start) ||
            (kind == JOB_STOP && u->refuse_manual_stop) ||
            (IN_SET(kind, JOB_RESTART, JOB_TRY_RESTART) && (u->refuse_manual_start || u->refuse_manual_stop)))
                return sd_bus_error_setf(error, BUS_ERROR_ONLY_BY_DEPENDENCY,
                                         "Operation refused, unit %s may be requested by dependency only.", u->name);

        if ((streq(mode, "isolate") && (kind != JOB_START || !u->allow_isolate)) ||
            (streq(mode, "triggering") && kind != JOB_STOP))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid mode %s for %s.", mode, u->name);
        if (u->job && u->job->kind != kind && (u->job->irreversible || streq(mode, "fail")))
                return sd_bus_error_setf(error, BUS_ERROR_TRANSACTION_IS_DESTRUCTIVE,
                                         "Conflicting job for %s.", u->name);

        bool merged = u->job && u->job->kind == kind;
        if (!merged && (u->job || IN_SET(kind, JOB_RESTART, JOB_TRY_RESTART))) {
                r = unit_check_job(u, kind, mode);
                if (r == -ENOENT)
                        return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Missing dependency for %s.", u->name);
                if (r == -ELOOP)
                        return sd_bus_error_setf(error, BUS_ERROR_TRANSACTION_ORDER_IS_CYCLIC, "Ordering cycle for %s.", u->name);
                if (r == -EDEADLK)
                        return sd_bus_error_setf(error, BUS_ERROR_TRANSACTION_IS_DESTRUCTIVE, "Conflicting job for %s.", u->name);
                if (r < 0)
                        return r;
        }
        j = manager_enqueue_job(u->manager, u, kind);
        if (!j)
                return -ENOMEM;
        if (!merged)
                job_set_mode(j, mode);
        else if (streq(mode, "replace-irreversibly"))
                j->irreversible = true;
        /* Only queue here: applying the job may fork children or complete
         * other jobs synchronously, which must not re-enter the event loop
         * from inside this bus callback. The daemon loop dispatches it. */
        manager_queue_job(u->manager, j);
        return sd_bus_reply_method_return(message, "o", j->path);
}

static int unit_method_start(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_START, error);
}
static int unit_method_stop(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_STOP, error);
}
static int unit_method_reload(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RELOAD, error);
}
static int unit_method_reload_or_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RELOAD_OR_RESTART, error);
}
static int unit_method_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RESTART, error);
}
static int unit_method_reload_or_try_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RELOAD_OR_TRY_RESTART, error);
}
static int unit_method_try_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_TRY_RESTART, error);
}

void unit_reset_failed(Unit *u) {
        u->n_restarts = 0;
        u->restart_window_start = 0;
        u->n_starts = 0;
        ratelimit_reset(&u->trigger_limit);
        (void) unit_save_state(u);
        if (u->active_state == UNIT_FAILED) {
                unit_set_result(u, "success");
                unit_set_state(u, UNIT_INACTIVE, "dead");
        }
}

int unit_method_reset_failed(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        unit_reset_failed(ASSERT_PTR(userdata));
        return sd_bus_reply_method_return(message, NULL);
}

static int unit_method_ref(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = bus_unit_add_ref(u, message);
        if (r < 0)
                return sd_bus_error_set_errnof(error, r, "Failed to reference unit: %m");
        return sd_bus_reply_method_return(message, NULL);
}

static int unit_method_unref(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = bus_unit_remove_ref(u, message);
        if (r < 0)
                return sd_bus_error_set_errnof(error, r, "Failed to unreference unit: %m");
        return sd_bus_reply_method_return(message, NULL);
}

int unit_method_kill(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Unit *u = ASSERT_PTR(userdata);
        const char *whom;
        int32_t signo;
        KillWhom w;
        int r;

        /* bus_unit_method_kill() in the pinned src/core/dbus-unit.c: an
         * empty whom means "all"; *-fail variants surface NoSuchProcess. */
        r = sd_bus_message_read(message, "si", &whom, &signo);
        if (r < 0)
                return r;
        if (isempty(whom))
                w = KILL_ALL;
        else {
                w = kill_whom_from_string(whom);
                if (w < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid whom argument: %s", whom);
        }
        if (!SIGNAL_VALID(signo))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Signal number out of range.");
        r = unit_kill(u, w, signo, error);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

int unit_method_get_processes(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Unit *u = ASSERT_PTR(userdata);
        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(sus)");
        if (r < 0)
                return r;
        _cleanup_free_ char *prefix = NULL;
        if (u->type == UNIT_SLICE) {
                r = unit_logical_path(u, &prefix);
                if (r < 0)
                        return r;
        }
        for (Unit *member = u->manager->units; member; member = member->next) {
                _cleanup_free_ char *cg = NULL;

                if (member->main_pid <= 0 || (!prefix && member != u))
                        continue;
                r = unit_logical_path(member, &cg);
                if (r < 0)
                        return r;
                if (prefix && !path_startswith(cg, prefix))
                        continue;
                r = sd_bus_message_append(reply, "(sus)", cg, (uint32_t) member->main_pid, "");
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

/* --- vtables -------------------------------------------------------------------- */

#define UNIT_PROP(name, sig, getter, flags) \
        SD_BUS_PROPERTY(name, sig, getter, 0, flags)

static const sd_bus_vtable bus_unit_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD_WITH_ARGS("Start", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_start, 0),
        SD_BUS_METHOD_WITH_ARGS("Stop", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_stop, 0),
        SD_BUS_METHOD_WITH_ARGS("Reload", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_reload, 0),
        SD_BUS_METHOD_WITH_ARGS("Restart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("TryRestart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_try_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrRestart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_reload_or_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrTryRestart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_reload_or_try_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("Kill", SD_BUS_ARGS("s", whom, "i", signal), SD_BUS_NO_RESULT,
                                unit_method_kill, 0),
        SD_BUS_METHOD("ResetFailed", NULL, NULL, unit_method_reset_failed, 0),
        SD_BUS_METHOD("Ref", NULL, NULL, unit_method_ref, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Unref", NULL, NULL, unit_method_unref, SD_BUS_VTABLE_UNPRIVILEGED),

        UNIT_PROP("Id", "s", unit_prop_id, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Names", "as", unit_prop_names, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Following", "s", unit_prop_empty_s, 0),
        UNIT_PROP("Requires", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Requisite", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Wants", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("BindsTo", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PartOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Upholds", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RequiredBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RequisiteOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WantedBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("BoundBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UpheldBy", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ConsistsOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Conflicts", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ConflictedBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Before", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("After", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnSuccess", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnSuccessOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnFailure", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnFailureOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Triggers", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggeredBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PropagatesReloadTo", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReloadPropagatedFrom", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PropagatesStopTo", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StopPropagatedFrom", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JoinsNamespaceOf", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SliceOf", "as", unit_prop_strv, 0),
        UNIT_PROP("RequiresMountsFor", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WantsMountsFor", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Documentation", "as", unit_prop_documentation, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Description", "s", unit_prop_description, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("AccessSELinuxContext", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LoadState", "s", unit_prop_load_state, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ActiveState", "s", unit_prop_active_state, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("FreezerState", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("SubState", "s", unit_prop_sub_state, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("FragmentPath", "s", unit_prop_fragment_path, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SourcePath", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DropInPaths", "as", unit_prop_dropins, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UnitFileState", "s", unit_prop_unit_file_state, 0),
        UNIT_PROP("UnitFilePreset", "s", unit_prop_const_s, 0),
        UNIT_PROP("StateChangeTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StateChangeTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveExitTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveExitTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveEnterTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveEnterTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveExitTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveExitTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveEnterTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveEnterTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("CanStart", "b", unit_prop_can, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanStop", "b", unit_prop_can, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanReload", "b", unit_prop_can, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanIsolate", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanClean", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanFreeze", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanLiveMount", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Job", "(uo)", unit_prop_job, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StopWhenUnneeded", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RefuseManualStart", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RefuseManualStop", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("AllowIsolate", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DefaultDependencies", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SurviveFinalKillSignal", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnSuccessJobMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnFailureJobMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("IgnoreOnIsolate", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NeedDaemonReload", "b", unit_prop_bool, 0),
        UNIT_PROP("Markers", "as", unit_prop_empty_as, 0),
        UNIT_PROP("JobTimeoutUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JobRunningTimeoutUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JobTimeoutAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JobTimeoutRebootArgument", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ConditionResult", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AssertResult", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ConditionTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ConditionTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AssertTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AssertTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("Conditions", "a(sbbsi)", unit_prop_conditions, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("Asserts", "a(sbbsi)", unit_prop_conditions, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("LoadError", "(ss)", unit_prop_load_error, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Transient", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Perpetual", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StartLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StartLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StartLimitAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FailureAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FailureActionExitStatus", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SuccessAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SuccessActionExitStatus", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RebootArgument", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("InvocationID", "ay", unit_prop_invocation_id, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("CollectMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Refs", "as", unit_prop_refs, 0),
        UNIT_PROP("ActivationDetails", "a(ss)", unit_prop_empty_activation_details, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("DebugInvocation", "b", unit_prop_bool, 0),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_service_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("Type", "s", unit_prop_type, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExitType", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Restart", "s", unit_prop_restart, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PIDFile", "s", unit_prop_pid_file, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NotifyAccess", "s", unit_prop_notify_access, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("RestartUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartSteps", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartMaxDelayUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartUSecNext", "t", unit_prop_t, 0),
        UNIT_PROP("TimeoutStartUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutStopUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutAbortUSec", "t", unit_prop_t, 0),
        UNIT_PROP("TimeoutStartFailureMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutStopFailureMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RuntimeMaxUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RuntimeRandomizedExtraUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WatchdogUSec", "t", unit_prop_t, 0),
        UNIT_PROP("WatchdogTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("WatchdogTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("RootDirectoryStartOnly", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RemainAfterExit", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("GuessMainPID", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        /* bus_kill_vtable in the pinned src/core/dbus-kill.c */
        UNIT_PROP("KillMode", "s", unit_prop_kill_mode, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KillSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartKillSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FinalKillSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SendSIGKILL", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SendSIGHUP", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WatchdogSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartPreventExitStatus", "(aiai)", unit_prop_exit_status_set, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartForceExitStatus", "(aiai)", unit_prop_exit_status_set, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SuccessExitStatus", "(aiai)", unit_prop_exit_status_set, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MainPID", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ControlPID", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("BusName", "s", unit_prop_bus_name, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FileDescriptorStoreMax", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NFileDescriptorStore", "u", unit_prop_u, 0),
        UNIT_PROP("FileDescriptorStorePreserve", "s", unit_prop_const_s, 0),
        UNIT_PROP("StatusText", "s", unit_prop_status_text, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StatusErrno", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StatusBusError", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StatusVarlinkError", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ReloadResult", "s", unit_prop_reload_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("CleanResult", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("LiveMountResult", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("USBFunctionDescriptors", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("USBFunctionStrings", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UID", "u", unit_prop_identity_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("GID", "u", unit_prop_identity_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("NRestarts", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("OOMPolicy", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OpenFile", "a(sst)", unit_prop_empty_triples, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExtraFileDescriptorNames", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReloadSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExecMainStartTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainStartTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainExitTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainExitTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainHandoffTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainHandoffTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainPID", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainCode", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainStatus", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecCondition", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecConditionEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPre", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPreEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStart", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPostEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecReload", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecReloadEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStop", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPostEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        /* ExecContext properties (subset relevant to this manager) */
        UNIT_PROP("Environment", "as", unit_prop_environment, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StandardInput", "s", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StandardOutput", "s", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StandardError", "s", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StateDirectory", "as", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StateDirectoryMode", "u", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CacheDirectory", "as", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CacheDirectoryMode", "u", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LogsDirectory", "as", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LogsDirectoryMode", "u", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RuntimeDirectoryPreserve", "s", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RuntimeDirectory", "as", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RuntimeDirectoryMode", "u", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("EnvironmentFiles", "a(sb)", unit_prop_environment_files, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassEnvironment", "as", unit_prop_strv, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UnsetEnvironment", "as", unit_prop_strv, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WorkingDirectory", "s", unit_prop_working_directory, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RootDirectory", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("User", "s", unit_prop_user, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Group", "s", unit_prop_group, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SameProcessGroup", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SupplementaryGroups", "as", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UMask", "u", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Nice", "i", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LimitNOFILE", "t", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LimitNOFILESoft", "t", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LimitNPROC", "t", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LimitNPROCSoft", "t", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LimitCORE", "t", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LimitCORESoft", "t", service_prop_execution, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Slice", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ControlGroup", "s", unit_prop_control_group, 0),
        UNIT_PROP("ControlGroupId", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryPeak", "t", unit_prop_t, 0),
        UNIT_PROP("MemorySwapCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("MemorySwapPeak", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryZSwapCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryAvailable", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveMemoryMax", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveMemoryHigh", "t", unit_prop_t, 0),
        UNIT_PROP("CPUUsageNSec", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveCPUs", "ay", unit_prop_invocation_id, 0),
        UNIT_PROP("EffectiveMemoryNodes", "ay", unit_prop_invocation_id, 0),
        UNIT_PROP("TasksCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveTasksMax", "t", unit_prop_t, 0),
        UNIT_PROP("IPIngressBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IPIngressPackets", "t", unit_prop_t, 0),
        UNIT_PROP("IPEgressBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IPEgressPackets", "t", unit_prop_t, 0),
        UNIT_PROP("IOReadBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IOReadOperations", "t", unit_prop_t, 0),
        UNIT_PROP("IOWriteBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IOWriteOperations", "t", unit_prop_t, 0),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_slice_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("GetProcesses", NULL, "a(sus)", unit_method_get_processes, SD_BUS_VTABLE_UNPRIVILEGED),
        UNIT_PROP("Slice", "s", unit_prop_const_s, 0),
        UNIT_PROP("ControlGroup", "s", unit_prop_control_group, 0),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_target_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_VTABLE_END
};

/* Property names/signatures: man/org.freedesktop.systemd1.xml, Timer/Path. */
static const sd_bus_vtable bus_timer_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("Unit", "s", unit_prop_timer_unit, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimersMonotonic", "a(stt)", unit_prop_timers_monotonic, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("TimersCalendar", "a(sst)", unit_prop_timers_calendar, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("OnClockChange", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnTimezoneChange", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NextElapseUSecRealtime", "t", unit_prop_t, 0),
        UNIT_PROP("NextElapseUSecMonotonic", "t", unit_prop_t, 0),
        UNIT_PROP("LastTriggerUSec", "t", unit_prop_t, 0),
        UNIT_PROP("LastTriggerUSecMonotonic", "t", unit_prop_t, 0),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AccuracyUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RandomizedDelayUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FixedRandomDelay", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Persistent", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WakeSystem", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RemainAfterElapse", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DeferReactivation", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_path_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("Unit", "s", unit_prop_path_unit, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Paths", "a(ss)", unit_prop_paths, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MakeDirectory", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DirectoryMode", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("TriggerLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggerLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_socket_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("BindIPv6Only", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Backlog", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SocketUser", "s", unit_prop_socket_user, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SocketGroup", "s", unit_prop_socket_group, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SocketMode", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DirectoryMode", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Accept", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FlushPending", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Writable", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAlive", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAliveTimeUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAliveIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAliveProbes", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DeferAcceptUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NoDelay", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Priority", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReceiveBuffer", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SendBuffer", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("IPTOS", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("IPTTL", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FreeBind", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Transparent", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Broadcast", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Symlinks", "as", unit_prop_strv, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassCredentials", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassFileDescriptorsToExec", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassSecurity", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassPacketInfo", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Timestamping", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RemoveOnStop", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Listen", "a(ss)", unit_prop_listen, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Mark", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MaxConnections", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MaxConnectionsPerSource", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MessageQueueMaxMessages", "x", unit_prop_x, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MessageQueueMessageSize", "x", unit_prop_x, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TCPCongestion", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReusePort", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SmackLabel", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SmackLabelIPIn", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SmackLabelIPOut", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("NConnections", "u", unit_prop_u, 0),
        UNIT_PROP("NAccepted", "u", unit_prop_u, 0),
        UNIT_PROP("NRefused", "u", unit_prop_u, 0),
        UNIT_PROP("FileDescriptorName", "s", unit_prop_empty_s, 0),
        UNIT_PROP("SocketProtocol", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggerLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggerLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PollLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PollLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DeferTriggerUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExecStartPre", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPre", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("Environment", "as", unit_prop_environment, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WorkingDirectory", "s", unit_prop_working_directory, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Slice", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ControlGroup", "s", unit_prop_control_group, 0),
        UNIT_PROP("MemoryCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("CPUUsageNSec", "t", unit_prop_t, 0),
        UNIT_PROP("TasksCurrent", "t", unit_prop_t, 0),
        SD_BUS_VTABLE_END
};

int bus_setup_vtables(BusContext *c, sd_bus *bus) {
        Manager *m = c->manager;
        int r;

        r = sd_bus_add_object_vtable(bus, NULL, "/org/freedesktop/systemd1",
                                     "org.freedesktop.systemd1.Manager", bus_manager_vtable, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Unit", bus_unit_vtable, unit_find, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Service", bus_service_vtable, unit_find_service, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Target", bus_target_vtable, unit_find_target_or_slice, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Slice", bus_slice_vtable, unit_find_target_or_slice, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Socket", bus_socket_vtable, unit_find_socket, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Timer", bus_timer_vtable, unit_find_timer, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Path", bus_path_vtable, unit_find_path, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/job",
                                       "org.freedesktop.systemd1.Job", bus_job_vtable, job_find, m);
        if (r < 0)
                return r;
        r = sd_bus_add_object_manager(bus, NULL, "/org/freedesktop/systemd1");
        if (r < 0)
                return r;
        return 0;
}
