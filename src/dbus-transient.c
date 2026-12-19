/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* D-Bus compatibility layer: org.freedesktop.systemd1 on the private socket
 * (and, when available, on the container's system bus). Signatures follow
 * vendor/systemd/man/org.freedesktop.systemd1.xml. */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include "alloc-util.h"
#include "bus-common-errors.h"
#include "bus-internal.h"
#include "env-util.h"
#include "fd-util.h"
#include "fileio.h"
#include "log.h"
#include "parse-util.h"
#include "path-util.h"
#include "set.h"
#include "signal-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "user-util-lite.h"
#include "user-util.h"
#include "dbus-internal.h"

/* --- transient units ----------------------------------------------------------
 * StartTransientUnit: method_start_transient_unit()/transient_unit_from_message()
 * in the pinned src/core/dbus-manager.c, bus_unit_set_properties() in
 * dbus-unit.c and the per-type setters in dbus-service.c/dbus-execute.c.
 * Properties are validated in a first pass (sd_bus_message_rewind) and
 * applied in a second, so an invalid property leaves no unit behind. */

/* ignore_setting() in config.c: one warning per unsupported setting. */
static void transient_warn_ignored(const char *name) {
        static Set *warned = NULL;

        if (set_contains(warned, name))
                return;
        if (set_put_strdup(&warned, name) < 0)
                return;
        log_warning("Transient property %s is outside systemd-lite's scope; ignoring.", name);
}

static bool transient_collect_mode_valid(const char *s) {
        return STR_IN_SET(s, "inactive", "inactive-or-failed");
}

static void command_append(Command **list, Command *c) {
        while (*list)
                list = &(*list)->next;
        *list = c;
}

DEFINE_TRIVIAL_CLEANUP_FUNC(Command*, command_free);

/* bus_set_transient_exec_command() in dbus-execute.c: a(sasb) or a(sasas);
 * an empty array resets the list. */
static int transient_set_exec(
                Unit *u,
                const char *name,
                CommandPhase phase,
                bool ex,
                sd_bus_message *message,
                bool apply,
                sd_bus_error *error) {

        _cleanup_(command_freep) Command *pending = NULL;
        size_t n = 0;
        int r;

        r = sd_bus_message_enter_container(message, 'a', ex ? "(sasas)" : "(sasb)");
        if (r < 0)
                return r;
        while ((r = sd_bus_message_enter_container(message, 'r', ex ? "sasas" : "sasb")) > 0) {
                _cleanup_strv_free_ char **argv = NULL, **opts = NULL;
                _cleanup_free_ char *path = NULL;
                const char *p;
                int b = 0;
                bool ignore = false, no_expand = false;

                r = sd_bus_message_read(message, "s", &p);
                if (r < 0)
                        return r;
                if (!path_is_absolute(p) && !filename_is_valid(p))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                                 "\"%s\" is neither a valid executable name nor an absolute path", p);
                r = sd_bus_message_read_strv(message, &argv);
                if (r < 0)
                        return r;
                if (strv_isempty(argv))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "\"%s\" argv cannot be empty", name);
                if (ex) {
                        r = sd_bus_message_read_strv(message, &opts);
                        if (r < 0)
                                return r;
                        STRV_FOREACH(o, opts) {
                                if (streq(*o, "ignore-failure"))
                                        ignore = true;
                                else if (streq(*o, "no-env-expand"))
                                        no_expand = true;
                                else if (STR_IN_SET(*o, "privileged", "no-setuid", "ambient"))
                                        transient_warn_ignored(*o);
                                else
                                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                                                 "Unknown %s flag: %s", name, *o);
                        }
                } else {
                        r = sd_bus_message_read(message, "b", &b);
                        if (r < 0)
                                return r;
                        ignore = b;
                }
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        return r;
                n++;
                if (!apply)
                        continue;

                path = strdup(p);
                if (!path)
                        return -ENOMEM;
                path_simplify(path);
                Command *c = new0(Command, 1);
                if (!c)
                        return -ENOMEM;
                *c = (Command) {
                        .path = TAKE_PTR(path),
                        .argv = TAKE_PTR(argv),
                        .ignore_failure = ignore,
                        .no_env_expand = no_expand,
                };
                command_append(&pending, c);
        }
        if (r < 0)
                return r;
        r = sd_bus_message_exit_container(message);
        if (r < 0)
                return r;
        if (apply) {
                if (n == 0)
                        u->commands[phase] = command_free(u->commands[phase]);
                else
                        command_append(&u->commands[phase], TAKE_PTR(pending));
        }
        return 1;
}

static int transient_set_strv(
                Unit *u _unused_,
                const char *name,
                char ***list,
                sd_bus_message *message,
                bool apply,
                int (*valid)(char **),
                sd_bus_error *error) {

        _cleanup_strv_free_ char **l = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &l);
        if (r < 0)
                return r;
        if (valid && !valid(l))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s list.", name);
        if (apply) {
                if (strv_isempty(l))
                        *list = strv_free(*list);
                else if (strv_extend_strv(list, l, false) < 0)
                        return -ENOMEM;
        }
        return 1;
}

static int transient_env_names_valid(char **l) {
        return strv_env_name_or_assignment_is_valid(l);
}

static int transient_set_environment(Unit *u, sd_bus_message *message, bool apply, sd_bus_error *error) {
        _cleanup_strv_free_ char **l = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &l);
        if (r < 0)
                return r;
        if (!strv_env_is_valid(l))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid environment block.");
        if (apply) {
                if (strv_isempty(l))
                        u->environment = strv_free(u->environment);
                else {
                        /* bus_exec_context_set_transient_property(): the values
                         * are taken verbatim; % specifiers are not expanded for
                         * transient properties (unit_write_setting only escapes
                         * them for the on-disk copy, which we do not keep). */
                        char **merged = strv_env_merge(u->environment, l);
                        if (!merged)
                                return -ENOMEM;
                        strv_free(u->environment);
                        u->environment = merged;
                }
        }
        return 1;
}

/* bus_append_timer_property() in vendor/systemd/src/shared/bus-unit-util.c. */
static int transient_set_timer(Unit *u, sd_bus_message *message, bool calendar, bool apply) {
        const char *signature = calendar ? "(ss)" : "(st)";
        int r = sd_bus_message_enter_container(message, 'a', signature);
        if (r < 0)
                return r;

        bool empty = true;
        for (;;) {
                const char *kind, *value = NULL;
                uint64_t usec = 0;
                _cleanup_(calendar_spec_freep) CalendarSpec *spec = NULL;

                r = calendar ? sd_bus_message_read(message, "(ss)", &kind, &value) :
                               sd_bus_message_read(message, "(st)", &kind, &usec);
                if (r < 0)
                        return r;
                if (r == 0)
                        break;
                empty = false;
                if (calendar) {
                        if (!streq(kind, "OnCalendar") || calendar_spec_from_string(value, &spec) < 0)
                                return -EINVAL;
                } else if (!STR_IN_SET(kind, "OnActiveSec", "OnBootSec", "OnStartupSec",
                                       "OnUnitActiveSec", "OnUnitInactiveSec"))
                        return -EINVAL;
                if (!apply)
                        continue;

                TimerSpec *t = new0(TimerSpec, 1);
                if (!t)
                        return -ENOMEM;
                *t = (TimerSpec) {
                        .kind = strdup(kind),
                        .value = strdup(value ?: ""),
                        .usec = usec,
                        .calendar = TAKE_PTR(spec),
                        .next = u->timers,
                };
                u->timers = t;
                if (!t->kind || !t->value)
                        return -ENOMEM;
        }
        if (empty && apply)
                u->timers = timer_spec_free(u->timers);
        r = sd_bus_message_exit_container(message);
        return r < 0 ? r : 1;
}

/* bus_append_path_property() and bus_append_socket_property() encode
 * repeating settings as arrays of (kind, value), cleared by an empty array. */
static int transient_set_trigger(Unit *u, sd_bus_message *message, bool apply) {
        bool empty = true;
        const char *kind, *value;
        int r;

        r = sd_bus_message_enter_container(message, 'a', "(ss)");
        if (r <= 0)
                return r < 0 ? r : -EINVAL;
        while ((r = sd_bus_message_read(message, "(ss)", &kind, &value)) > 0) {
                empty = false;
                if (u->type == UNIT_SOCKET) {
                        if (!STR_IN_SET(kind, "Stream", "SequentialPacket", "Datagram", "FIFO") ||
                            isempty(value) || (streq(kind, "FIFO") && !path_is_absolute(value)))
                                return -EINVAL;
                        if (!apply)
                                continue;
                        SocketListen **tail = &u->listen;
                        while (*tail)
                                tail = &(*tail)->next;
                        *tail = new0(SocketListen, 1);
                        if (!*tail)
                                return -ENOMEM;
                        **tail = (SocketListen) { .kind = strdup(kind), .address = strdup(value), .fd = -EBADF };
                        if (!(*tail)->kind || !(*tail)->address)
                                return -ENOMEM;
                } else {
                        if (!STR_IN_SET(kind, "PathExists", "PathExistsGlob", "PathChanged",
                                        "PathModified", "DirectoryNotEmpty") || !path_is_absolute(value))
                                return -EINVAL;
                        if (!apply)
                                continue;
                        PathSpec *p = new0(PathSpec, 1);
                        if (!p)
                                return -ENOMEM;
                        *p = (PathSpec) { .kind = strdup(kind), .path = strdup(value), .next = u->paths };
                        u->paths = p;
                        if (!p->kind || !p->path)
                                return -ENOMEM;
                }
        }
        if (r < 0)
                return r;
        if (apply && empty) {
                u->listen = socket_listen_free(u->listen);
                u->paths = path_spec_free(u->paths);
        }
        return sd_bus_message_exit_container(message);
}

/* One (sv) entry. Returns 1 when handled, 0 for an unknown property,
 * negative on error. apply=false only validates/consumes the value. */
static int transient_set_property(
                Unit *u,
                const char *name,
                sd_bus_message *message,
                bool apply,
                bool *ret_add_ref,
                sd_bus_error *error) {

        const char *s;
        int b;
        uint64_t t;
        uint32_t u32;
        CommandPhase phase;
        ServiceKind kind;
        int r;

        if ((u->type == UNIT_SOCKET && STR_IN_SET(name, "MaxConnections", "MaxConnectionsPerSource")) ||
            (IN_SET(u->type, UNIT_SOCKET, UNIT_PATH) && streq(name, "TriggerLimitBurst"))) {
                r = sd_bus_message_read(message, "u", &u32);
                if (r <= 0)
                        return r;
                if (apply) {
                        if (streq(name, "MaxConnections"))
                                u->max_connections = u32;
                        else if (streq(name, "MaxConnectionsPerSource"))
                                u->max_connections_per_source = u32;
                        else
                                u->trigger_burst = u32;
                }
                return 1;
        }
        if (IN_SET(u->type, UNIT_SOCKET, UNIT_PATH) && streq(name, "TriggerLimitIntervalUSec")) {
                r = sd_bus_message_read(message, "t", &t);
                if (r > 0 && apply)
                        u->trigger_interval = t;
                return r;
        }
        if ((u->type == UNIT_SOCKET && streq(name, "Listen")) ||
            (u->type == UNIT_PATH && streq(name, "Paths")))
                return transient_set_trigger(u, message, apply);
        if ((u->type == UNIT_SOCKET && STR_IN_SET(name, "Accept", "RemoveOnStop")) ||
            (u->type == UNIT_PATH && streq(name, "MakeDirectory")) ||
            (u->type == UNIT_TIMER && streq(name, "FixedRandomDelay"))) {
                r = sd_bus_message_read(message, "b", &b);
                if (r <= 0)
                        return r;
                if (apply) {
                        if (streq(name, "Accept"))
                                u->accept = b;
                        else if (streq(name, "MakeDirectory"))
                                u->path_make_directory = b;
                        else if (streq(name, "RemoveOnStop"))
                                u->remove_on_stop = b;
                        else
                                u->fixed_random_delay = b;
                }
                return 1;
        }
        if (u->type == UNIT_TIMER) {
                if (STR_IN_SET(name, "TimersMonotonic", "TimersCalendar"))
                        return transient_set_timer(u, message, streq(name, "TimersCalendar"), apply);
                if (STR_IN_SET(name, "AccuracyUSec", "RandomizedDelayUSec")) {
                        r = sd_bus_message_read(message, "t", &t);
                        if (r < 0)
                                return r;
                        if (apply) {
                                if (streq(name, "AccuracyUSec"))
                                        u->timer_accuracy_usec = t;
                                else
                                        u->timer_random_usec = t;
                        }
                        return 1;
                }
                if (STR_IN_SET(name, "Persistent", "RemainAfterElapse")) {
                        int enabled;
                        r = sd_bus_message_read(message, "b", &enabled);
                        if (r < 0)
                                return r;
                        if (apply) {
                                if (streq(name, "Persistent"))
                                        u->timer_persistent = enabled;
                                else
                                        u->timer_remain_after_elapse = enabled;
                        }
                        return 1;
                }
        }

        /* Unit interface (bus_unit_set_transient_property / live property) */
        if (streq(name, "Description")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (apply && free_and_strdup(&u->description, empty_to_null(s)) < 0)
                        return -ENOMEM;
                return 1;
        }
        if (STR_IN_SET(name, "Requires", "Wants", "BindsTo", "PartOf", "Conflicts", "Before", "After",
                       "Requisite", "RequiresOverridable", "OnFailure")) {
                _cleanup_strv_free_ char **l = NULL;
                DependencyKind k = streq(name, "Requisite") ? DEP_REQUISITE :
                                   streq(name, "OnFailure") ? DEP_ON_FAILURE :
                                   STR_IN_SET(name, "Requires", "RequiresOverridable") ? DEP_REQUIRES :
                                   streq(name, "Wants") ? DEP_WANTS :
                                   streq(name, "BindsTo") ? DEP_BINDS_TO :
                                   streq(name, "PartOf") ? DEP_PART_OF :
                                   streq(name, "Conflicts") ? DEP_CONFLICTS :
                                   streq(name, "Before") ? DEP_BEFORE : DEP_AFTER;
                r = sd_bus_message_read_strv(message, &l);
                if (r < 0)
                        return r;
                STRV_FOREACH(n, l)
                        if (!unit_name_is_valid(*n, UNIT_NAME_ANY))
                                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name '%s'", *n);
                if (apply) {
                        if (strv_isempty(l)) {
                                Dependency **p = &u->dependencies;
                                while (*p) {
                                        if ((*p)->kind == k) {
                                                Dependency *dead = *p;
                                                *p = dead->next;
                                                free(dead->name);
                                                free(dead);
                                        } else
                                                p = &(*p)->next;
                                }
                        } else
                                STRV_FOREACH(n, l) {
                                        r = unit_add_dependency(u, k, *n);
                                        if (r < 0)
                                                return r;
                                }
                }
                return 1;
        }
        if (STR_IN_SET(name, "RefuseManualStart", "RefuseManualStop", "DefaultDependencies",
                       "IgnoreOnIsolate", "AllowIsolate", "StopWhenUnneeded")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply) {
                        if (streq(name, "RefuseManualStart"))
                                u->refuse_manual_start = b;
                        else if (streq(name, "RefuseManualStop"))
                                u->refuse_manual_stop = b;
                        else if (streq(name, "AllowIsolate"))
                                u->allow_isolate = b;
                        else if (streq(name, "IgnoreOnIsolate"))
                                u->ignore_on_isolate = b;
                        else if (streq(name, "DefaultDependencies"))
                                u->default_dependencies = b;
                        /* StopWhenUnneeded: parsed, no automatic stop logic */
                }
                return 1;
        }
        if (streq(name, "StartLimitBurst")) {
                r = sd_bus_message_read(message, "u", &u32);
                if (r < 0)
                        return r;
                if (apply)
                        u->restart_burst = u32;
                return 1;
        }
        if (streq(name, "StartLimitIntervalUSec")) {
                r = sd_bus_message_read(message, "t", &t);
                if (r < 0)
                        return r;
                if (apply)
                        u->restart_interval_usec = t;
                return 1;
        }
        if (streq(name, "CollectMode")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!transient_collect_mode_valid(s))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid CollectMode setting: %s", s);
                if (apply)
                        u->collect_inactive_or_failed = streq(s, "inactive-or-failed");
                return 1;
        }
        if (streq(name, "AddRef")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply)
                        *ret_add_ref = b;
                return 1;
        }
        if (streq(name, "Documentation"))
                return transient_set_strv(u, name, &u->documentation, message, apply, NULL, error);
        if (streq(name, "Slice") && IN_SET(u->type, UNIT_SERVICE, UNIT_SOCKET)) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s) && !slice_name_is_valid(s))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid slice: %s", s);
                if (apply) {
                        r = free_and_strdup(&u->slice, empty_to_null(s));
                        if (r < 0)
                                return r;
                }
                return 1;
        }
        if (streq(name, "JobTimeoutUSec")) {
                r = sd_bus_message_read(message, "t", &t);
                if (r < 0)
                        return r;
                if (apply)
                        u->job_timeout_usec = t;
                return 1;
        }
        if (STR_IN_SET(name, "SourcePath",
                       "JobRunningTimeoutUSec", "JobTimeoutAction", "JobTimeoutRebootArgument", "StartLimitAction",
                       "FailureAction", "SuccessAction", "FailureActionExitStatus", "SuccessActionExitStatus",
                       "RebootArgument", "OnSuccessJobMode", "OnFailureJobMode", "SurviveFinalKillSignal",
                       "Conditions", "Asserts")) {
                /* Non-goals: accepted so clients (systemd-run --property=)
                 * do not fail; warn once per setting. */
                r = sd_bus_message_skip(message, NULL);
                if (r < 0)
                        return r;
                transient_warn_ignored(name);
                return 1;
        }

        /* Service interface (bus_service_set_transient_property) */
        if (streq(name, "Type")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (streq(s, "simple"))
                        kind = SERVICE_SIMPLE;
                else if (streq(s, "exec"))
                        kind = SERVICE_EXEC;
                else if (streq(s, "forking"))
                        kind = SERVICE_FORKING;
                else if (STR_IN_SET(s, "notify", "notify-reload"))
                        kind = SERVICE_NOTIFY;
                else if (streq(s, "oneshot"))
                        kind = SERVICE_ONESHOT;
                else if (streq(s, "dbus"))
                        kind = SERVICE_DBUS;
                else if (streq(s, "idle")) {
                        transient_warn_ignored("Type=idle");
                        kind = SERVICE_SIMPLE;
                } else
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid Type setting: %s", s);
                if (apply) {
                        u->service_kind = kind;
                        u->notify_reload = streq(s, "notify-reload");
                }
                return 1;
        }
        if (streq(name, "Restart")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                static const struct {
                        const char *name;
                        RestartPolicy policy;
                } table[] = {
                        { "no", RESTART_NO }, { "on-success", RESTART_ON_SUCCESS },
                        { "on-failure", RESTART_ON_FAILURE }, { "on-abnormal", RESTART_ON_ABNORMAL },
                        { "on-watchdog", RESTART_ON_WATCHDOG }, { "on-abort", RESTART_ON_ABORT },
                        { "always", RESTART_ALWAYS },
                };
                for (size_t i = 0; i < ELEMENTSOF(table); i++)
                        if (streq(s, table[i].name)) {
                                if (apply)
                                        u->restart_policy = table[i].policy;
                                return 1;
                        }
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid Restart setting: %s", s);
        }
        if (STR_IN_SET(name, "RemainAfterExit", "GuessMainPID", "RootDirectoryStartOnly")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply && streq(name, "RemainAfterExit"))
                        u->remain_after_exit = b;
                return 1;
        }
        if (streq(name, "RestartSteps")) {
                r = sd_bus_message_read(message, "u", &u32);
                if (r < 0)
                        return r;
                if (apply)
                        u->restart_steps = u32;
                return 1;
        }
        if (STR_IN_SET(name, "RestartMaxDelayUSec", "WatchdogUSec", "RuntimeMaxUSec",
                       "RestartUSec", "TimeoutStartUSec", "TimeoutStopUSec", "TimeoutAbortUSec")) {
                r = sd_bus_message_read(message, "t", &t);
                if (r < 0)
                        return r;
                if (apply) {
                        if (streq(name, "RestartMaxDelayUSec"))
                                u->restart_max_delay_usec = t;
                        else if (streq(name, "RuntimeMaxUSec"))
                                u->runtime_max_usec = t;
                        else if (streq(name, "WatchdogUSec"))
                                u->watchdog_usec = t;
                        else if (streq(name, "RestartUSec"))
                                u->restart_usec = t;
                        else if (streq(name, "TimeoutStartUSec"))
                                u->timeout_start_usec = t;
                        else if (streq(name, "TimeoutStopUSec"))
                                u->timeout_stop_usec = t;
                }
                return 1;
        }
        if (streq(name, "NotifyAccess")) {
                NotifyAccess a;
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                a = notify_access_from_string(s);
                if (a < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid NotifyAccess setting: %s", s);
                if (apply)
                        u->notify_access = a;
                return 1;
        }
        if (streq(name, "BusName")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s) && !service_name_is_valid(s))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid BusName setting: %s", s);
                if (apply && free_and_strdup(&u->bus_name, empty_to_null(s)) < 0)
                        return -ENOMEM;
                return 1;
        }
        if (streq(name, "PIDFile")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s) && !path_is_absolute(s))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "PIDFile= path '%s' is not valid", s);
                if (apply && free_and_strdup(&u->pid_file, empty_to_null(s)) < 0)
                        return -ENOMEM;
                return 1;
        }
        /* bus_kill_context_set_transient_property() in the pinned
         * src/core/dbus-kill.c. dbus-broker's transient units send
         * KillMode=process. */
        if (streq(name, "KillMode")) {
                KillMode mode;
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                mode = kill_mode_from_string(s);
                if (mode < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid KillMode setting: %s", s);
                if (apply)
                        u->kill_mode = mode;
                return 1;
        }
        if (STR_IN_SET(name, "SendSIGHUP", "SendSIGKILL")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply) {
                        if (streq(name, "SendSIGHUP"))
                                u->send_sighup = b;
                        else
                                u->send_sigkill = b;
                }
                return 1;
        }
        if (STR_IN_SET(name, "KillSignal", "RestartKillSignal", "FinalKillSignal", "WatchdogSignal")) {
                int32_t signo;
                r = sd_bus_message_read(message, "i", &signo);
                if (r < 0)
                        return r;
                if (!signal_to_string_with_check(signo))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s setting: %d", name, signo);
                if (apply) {
                        if (streq(name, "KillSignal"))
                                u->kill_signal = signo;
                        else if (streq(name, "RestartKillSignal"))
                                u->restart_kill_signal = signo;
                        else if (streq(name, "WatchdogSignal"))
                                u->watchdog_signal = signo;
                        else
                                u->final_kill_signal = signo;
                }
                return 1;
        }
        if (u->type == UNIT_SERVICE &&
            STR_IN_SET(name, "RestartPreventExitStatus", "RestartForceExitStatus", "SuccessExitStatus")) {
                ExitFilter *filter = streq(name, "SuccessExitStatus") ? &u->success_exit :
                                     streq(name, "RestartPreventExitStatus") ? &u->prevent_exit : &u->force_exit;
                const int32_t *status, *signals;
                size_t n_status, n_signals;

                r = sd_bus_message_enter_container(message, 'r', "aiai");
                if (r < 0)
                        return r;
                r = sd_bus_message_read_array(message, 'i', (const void**) &status, &n_status);
                if (r < 0)
                        return r;
                r = sd_bus_message_read_array(message, 'i', (const void**) &signals, &n_signals);
                if (r < 0)
                        return r;
                for (size_t i = 0; i < n_status / sizeof(int32_t); i++) {
                        if (status[i] < 0 || status[i] > UINT8_MAX)
                                return -EINVAL;
                        if (apply)
                                filter->status[status[i]] = true;
                }
                for (size_t i = 0; i < n_signals / sizeof(int32_t); i++) {
                        if (signals[i] <= 0 || signals[i] >= NSIG)
                                return -EINVAL;
                        if (apply)
                                filter->signal[signals[i]] = true;
                }
                if (apply && n_status == 0 && n_signals == 0)
                        *filter = (ExitFilter) {};
                return sd_bus_message_exit_container(message);
        }
        phase = exec_phase_from_property(name);
        if (phase >= 0 && u->type == UNIT_SERVICE)
                return transient_set_exec(u, name, phase, endswith(name, "Ex"), message, apply, error);
        if (STR_IN_SET(name, "RestartMode", "RuntimeRandomizedExtraUSec", "FileDescriptorStoreMax",
                       "FileDescriptorStorePreserve", "TimeoutStartFailureMode", "TimeoutStopFailureMode",
                       "OOMPolicy", "ExitType", "ReloadSignal", "USBFunctionDescriptors",
                       "USBFunctionStrings", "PermissionsStartOnly", "OpenFile", "ExtraFileDescriptors")) {
                r = sd_bus_message_skip(message, NULL);
                if (r < 0)
                        return r;
                transient_warn_ignored(name);
                return 1;
        }

        /* ExecContext (bus_exec_context_set_transient_property) */
        if (streq(name, "SupplementaryGroups"))
                return transient_set_strv(u, name, &u->supplementary_groups, message, apply, NULL, error);
        if (streq(name, "UMask")) {
                r = sd_bus_message_read(message, "u", &u32);
                if (r < 0)
                        return r;
                if (u32 > 0777)
                        return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid UMask");
                if (apply)
                        u->file_creation_mask = u32;
                return 1;
        }
        if (streq(name, "Nice")) {
                int32_t level;

                r = sd_bus_message_read(message, "i", &level);
                if (r < 0)
                        return r;
                if (level < -20 || level > 19)
                        return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid Nice");
                if (apply)
                        u->nice_level = level;
                return 1;
        }
        if (STR_IN_SET(name, "LimitNOFILE", "LimitNOFILESoft", "LimitNPROC", "LimitNPROCSoft", "LimitCORE", "LimitCORESoft")) {
                int resource = startswith(name, "LimitNOFILE") ? RLIMIT_NOFILE :
                               startswith(name, "LimitCORE") ? RLIMIT_CORE : RLIMIT_NPROC;

                r = sd_bus_message_read(message, "t", &t);
                if (r < 0)
                        return r;
                if (!apply)
                        return 1;
                if (!u->limits[resource]) {
                        u->limits[resource] = new(struct rlimit, 1);
                        if (!u->limits[resource])
                                return -ENOMEM;
                        if (getrlimit(resource, u->limits[resource]) < 0)
                                return -errno;
                }
                if (endswith(name, "Soft")) {
                        u->limits[resource]->rlim_cur = t;
                        u->soft_limit_set[resource] = true;
                } else {
                        u->limits[resource]->rlim_max = t;
                        if (!u->soft_limit_set[resource])
                                u->limits[resource]->rlim_cur = t;
                }
                return 1;
        }
        if (streq(name, "SameProcessGroup")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply)
                        u->same_pgrp = b;
                return 1;
        }
        if (STR_IN_SET(name, "User", "Group")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s) && !valid_user_group_name(s, VALID_USER_ALLOW_NUMERIC|VALID_USER_RELAX))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s setting: %s", name, s);
                if (apply) {
                        char **p = streq(name, "User") ? &u->user : &u->group;
                        if (free_and_strdup(p, empty_to_null(s)) < 0)
                                return -ENOMEM;
                }
                return 1;
        }
        if (streq(name, "WorkingDirectory")) {
                bool missing_ok = false;
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s)) {
                        if (s[0] == '-') {
                                missing_ok = true;
                                s++;
                        }
                        if (!streq(s, "~") && !path_is_absolute(s))
                                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                                        "WorkingDirectory= expects an absolute path or '~'");
                }
                if (apply) {
                        if (isempty(s)) {
                                u->working_directory = mfree(u->working_directory);
                                u->working_directory_missing_ok = false;
                        } else {
                                /* bus_set_transient_path(): verbatim, no specifier
                                 * expansion for transient values ("~" is resolved at
                                 * spawn time like in a unit file). */
                                if (free_and_strdup(&u->working_directory, s) < 0)
                                        return -ENOMEM;
                                u->working_directory_missing_ok = missing_ok;
                        }
                }
                return 1;
        }
        if (streq(name, "Environment"))
                return transient_set_environment(u, message, apply, error);
        if (streq(name, "UnsetEnvironment"))
                return transient_set_strv(u, name, &u->unset_environment, message, apply, transient_env_names_valid, error);
        if (streq(name, "PassEnvironment"))
                return transient_set_strv(u, name, &u->pass_environment, message, apply, transient_env_names_valid, error);
        if (streq(name, "EnvironmentFiles")) {
                const char *path;
                int optional;
                bool empty = true;

                r = sd_bus_message_enter_container(message, 'a', "(sb)");
                if (r < 0)
                        return r;
                while ((r = sd_bus_message_read(message, "(sb)", &path, &optional)) > 0) {
                        empty = false;
                        if (!path_is_absolute(path))
                                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Expected absolute environment file path");
                        if (apply && strv_extendf(&u->environment_files, "%s%s", optional ? "-" : "", path) < 0)
                                return -ENOMEM;
                }
                if (r < 0)
                        return r;
                if (empty && apply)
                        u->environment_files = strv_free(u->environment_files);
                return sd_bus_message_exit_container(message);
        }
        if (streq(name, "ExecSearchPath"))
                return transient_set_strv(u, name, &u->exec_search_path, message, apply, NULL, error);
        if (streq(name, "StandardError")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!STR_IN_SET(s, "inherit", "null"))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                                 "Only StandardError=inherit/null is supported, got: %s", s);
                if (apply) {
                        if (streq(s, "inherit"))
                                u->standard_error = mfree(u->standard_error);
                        else if (free_and_strdup(&u->standard_error, s) < 0)
                                return -ENOMEM;
                }
                return 1;
        }
        if (STR_IN_SET(name, "StandardOutput", "StandardInput")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!STR_IN_SET(s, "inherit", "null", "journal", "journal+console", "kmsg", "tty",
                                "socket", "truncate", "file", "append"))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s setting: %s", name, s);
                if (!STR_IN_SET(s, "inherit", "null"))
                        transient_warn_ignored(name);
                return 1;
        }
        if (STR_IN_SET(name, "StandardInputFileDescriptor", "StandardOutputFileDescriptor",
                       "StandardErrorFileDescriptor")) {
                int32_t fd;
                r = sd_bus_message_read(message, "h", &fd);
                if (r < 0)
                        return r;
                if (fd < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid file descriptor for %s", name);
                if (apply) {
                        /* bus_set_transient_std_fd() in the pinned
                         * src/core/dbus-service.c: keep a CLOEXEC copy >= 3;
                         * unit_spawn() connects it to the child's stdio. */
                        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
                        if (copy < 0)
                                return -errno;
                        int *p = streq(name, "StandardInputFileDescriptor") ? &u->stdin_fd :
                                 streq(name, "StandardOutputFileDescriptor") ? &u->stdout_fd : &u->stderr_fd;
                        safe_close(*p);
                        *p = copy;
                }
                return 1;
        }
        if (STR_IN_SET(name, "SyslogIdentifier", "TTYPath", "TTYReset", "TTYVHangup",
                       "TTYVTDisallocate", "IgnoreSIGPIPE", "SetLoginEnvironment",
                       "RootDirectory", "RootImage", "MountFlags", "PAMName", "SELinuxContext", "AppArmorProfile",
                       "SmackProcessLabel", "NoNewPrivileges", "PrivateTmp", "PrivateDevices", "PrivateNetwork",
                       "PrivateUsers", "ProtectSystem", "ProtectHome", "ProtectKernelTunables", "ProtectKernelModules",
                       "ProtectControlGroups", "ReadWritePaths", "ReadOnlyPaths", "InaccessiblePaths", "BindPaths",
                       "BindReadOnlyPaths", "CapabilityBoundingSet", "AmbientCapabilities", "SystemCallFilter",
                       "RestrictNamespaces", "DevicePolicy", "DeviceAllow", "Delegate", "CPUAccounting",
                       "MemoryAccounting", "TasksAccounting", "IPAccounting", "CPUWeight", "CPUQuota", "MemoryMax",
                       "MemoryHigh", "MemoryLimit", "TasksMax", "IOSchedulingClass",
                       "IOSchedulingPriority", "CPUSchedulingPolicy", "CPUSchedulingPriority", "KeyringMode",
                       "RuntimeDirectory", "StateDirectory", "CacheDirectory", "LogsDirectory", "ConfigurationDirectory",
                       "RuntimeDirectoryPreserve", "DynamicUser", "RemoveIPC", "MemoryDenyWriteExecute",
                       "LockPersonality", "RestrictRealtime", "RestrictSUIDSGID", "MountAPIVFS", "PrivateIPC",
                       "ProtectHostname", "ProtectClock", "ProtectKernelLogs", "ProtectProc", "ProcSubset",
                       "PrivateMounts", "PrivatePIDs", "RootHash", "RootVerity", "ExtensionImages", "MountImages",
                       "LoadCredential", "SetCredential", "ImportCredential", "NetworkNamespacePath", "IPCNamespacePath",
                       "LogNamespace", "LogFilterPatterns", "LogLevelMax", "LogRateLimitIntervalUSec", "LogRateLimitBurst",
                       "LogExtraFields", "SecureBits", "TimerSlackNSec", "Personality", "CoredumpReceive",
                       "MemoryKSM", "MemoryTHPSwap", "OOMScoreAdjust", "CoredumpFilter", "NUMAPolicy", "NUMAMask",
                       "ExecPaths", "NoExecPaths", "ExecSearchPathEx", "StateDirectoryQuota", "RootEphemeral",
                       "RootImagePolicy", "MountImagePolicy", "ExtensionImagePolicy", "RootHashSignature",
                       "RootImageOptions", "BindLogSockets", "PrivateBPF", "BPFDelegateCommands", "BPFDelegateMaps",
                       "BPFDelegatePrograms", "BPFDelegateAttachments", "RestrictFileSystems", "RestrictNetworkInterfaces",
                       "NFTSet", "DelegateSubgroup", "MemoryZSwapMax", "MemoryZSwapWriteback", "StartupMemoryLow",
                       "StartupMemoryHigh", "StartupMemoryMax", "StartupMemorySwapMax", "StartupMemoryZSwapMax",
                       "DefaultMemoryMin", "DefaultMemoryLow", "DefaultStartupMemoryLow", "MemoryMin", "MemoryLow",
                       "MemorySwapMax", "ManagedOOMSwap", "ManagedOOMMemoryPressure", "ManagedOOMMemoryPressureLimit",
                       "ManagedOOMPreference", "MemoryPressureWatch", "MemoryPressureThresholdUSec", "CPUQuotaPeriodUSec",
                       "AllowedCPUs", "StartupAllowedCPUs", "AllowedMemoryNodes", "StartupAllowedMemoryNodes",
                       "DisableControllers", "DelegateControllers", "IPIngressFilterPath", "IPEgressFilterPath",
                       "SocketBindAllow", "SocketBindDeny", "StartupCPUWeight", "StartupIOWeight", "IOWeight",
                       "IODeviceWeight", "IOReadBandwidthMax", "IOWriteBandwidthMax", "IOReadIOPSMax", "IOWriteIOPSMax",
                       "IODeviceLatencyTargetUSec", "BlockIOWeight", "StartupBlockIOWeight", "BlockIODeviceWeight",
                       "BlockIOReadBandwidth", "BlockIOWriteBandwidth", "TasksMaxScale", "EffectiveCPUs",
                       "EffectiveMemoryNodes", "CPUAffinity", "CPUSchedulingResetOnFork", "LimitCPU", "LimitFSIZE",
                       "LimitDATA", "LimitSTACK", "LimitRSS", "LimitAS", "LimitMEMLOCK", "LimitLOCKS",
                       "LimitSIGPENDING", "LimitMSGQUEUE", "LimitNICE", "LimitRTPRIO", "LimitRTTIME")) {
                r = sd_bus_message_skip(message, NULL);
                if (r < 0)
                        return r;
                transient_warn_ignored(name);
                return 1;
        }
        if (STR_IN_SET(name, "Sockets")) {
                _cleanup_strv_free_ char **l = NULL;
                r = sd_bus_message_read_strv(message, &l);
                if (r < 0)
                        return r;
                STRV_FOREACH(n, l)
                        if (!endswith(*n, ".socket"))
                                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid Sockets= unit: %s", *n);
                if (apply) {
                        if (strv_isempty(l)) {
                                u->sockets = strv_free(u->sockets);
                                u->sockets_set = false;
                        } else {
                                STRV_FOREACH(n, l) {
                                        if (strv_extend(&u->sockets, *n) < 0)
                                                return -ENOMEM;
                                }
                                u->sockets_set = true;
                        }
                }
                return 1;
        }
        return 0;
}

static int transient_set_properties(
                Unit *u,
                sd_bus_message *message,
                bool *ret_add_ref,
                sd_bus_error *error) {

        bool for_real = false;
        int r;

        r = sd_bus_message_enter_container(message, 'a', "(sv)");
        if (r < 0)
                return r;
        for (;;) {
                const char *name;

                r = sd_bus_message_enter_container(message, 'r', "sv");
                if (r < 0)
                        return r;
                if (r == 0) {
                        if (for_real)
                                break;
                        r = sd_bus_message_rewind(message, false);
                        if (r < 0)
                                return r;
                        for_real = true;
                        continue;
                }
                r = sd_bus_message_read(message, "s", &name);
                if (r < 0)
                        return r;
                r = sd_bus_message_enter_container(message, 'v', NULL);
                if (r < 0)
                        return r;
                r = transient_set_property(u, name, message, for_real, ret_add_ref, error);
                if (r < 0)
                        return r;
                if (r == 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_PROPERTY_READ_ONLY,
                                                 "Cannot set property %s, or unknown property.", name);
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        return r;
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_exit_container(message);
}

/* unit_is_pristine() in the pinned src/core/unit.c. */
static bool unit_is_pristine(Unit *u) {
        return IN_SET(u->load_state, UNIT_NOT_FOUND, UNIT_LOADED) &&
               !u->fragment_path && !u->job && !u->transient && u->active_state == UNIT_INACTIVE &&
               u->phase == PHASE_IDLE && u->main_pid <= 0 && u->control_pid <= 0 && !u->start_requested;
}

typedef struct PendingTransient {
        Unit *unit;
        Job *job;
        UnitLoadState previous_state;
        bool add_ref, ref_added, was_referenced;
} PendingTransient;

static int transient_unit_from_message(
                Manager *m,
                sd_bus_message *message,
                const char *name,
                PendingTransient *pending,
                sd_bus_error *error) {

        Unit *u;
        int r;

        if (!unit_name_is_valid(name, UNIT_NAME_PLAIN|UNIT_NAME_INSTANCE))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name or type.");
        if (!IN_SET(unit_name_to_type(name), UNIT_SERVICE, UNIT_SOCKET, UNIT_TIMER, UNIT_PATH))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                         "Unit type %s does not support transient units.",
                                         unit_type_to_string(unit_name_to_type(name)));
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s.", name);
        if (u->load_state == UNIT_MASKED)
                return sd_bus_error_setf(error, BUS_ERROR_UNIT_MASKED, "Unit %s is masked.", name);
        if (!unit_is_pristine(u))
                return sd_bus_error_setf(error, BUS_ERROR_UNIT_EXISTS,
                                         "Unit %s was already loaded or has a fragment file.", name);

        pending->unit = u;
        pending->previous_state = u->load_state;
        pending->was_referenced = u->was_referenced;
        r = unit_make_transient(u);
        if (r < 0)
                return r;
        r = transient_set_properties(u, message, &pending->add_ref, error);
        if (r < 0)
                return r;
        for (int i = 0; i < _RLIMIT_MAX; i++)
                if (u->limits[i] && u->limits[i]->rlim_cur > u->limits[i]->rlim_max)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                                 "Soft limit exceeds hard limit for Limit%s.", rlimit_to_string(i));
        r = unit_validate_settings(u);
        if (r < 0)
                return u->load_state == UNIT_BAD_SETTING ? unit_validate_load_state(u, error) : r;
        return 0;
}

int method_start_transient_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name, *mode;
        _cleanup_free_ PendingTransient *pending = NULL;
        size_t n = 0;
        int r;

        r = sd_bus_message_read(message, "ss", &name, &mode);
        if (r < 0)
                return r;
        if (!STR_IN_SET(mode, "replace", "fail", "replace-irreversibly", "isolate",
                        "ignore-dependencies", "ignore-requirements", "triggering"))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Job mode %s is invalid.", mode);

        pending = new0(PendingTransient, 1);
        if (!pending)
                return -ENOMEM;
        n = 1;
        r = transient_unit_from_message(m, message, name, &pending[0], error);
        if (r < 0)
                goto rollback;
        r = sd_bus_message_enter_container(message, 'a', "(sa(sv))");
        if (r < 0)
                goto rollback;
        while ((r = sd_bus_message_enter_container(message, 'r', "sa(sv)")) > 0) {
                const char *aux_name;

                r = sd_bus_message_read(message, "s", &aux_name);
                if (r < 0)
                        goto rollback;
                if (!GREEDY_REALLOC(pending, n + 1)) {
                        r = -ENOMEM;
                        goto rollback;
                }
                pending[n] = (PendingTransient) {};
                r = transient_unit_from_message(m, message, aux_name, &pending[n++], error);
                if (r < 0)
                        goto rollback;
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        goto rollback;
        }
        if (r < 0)
                goto rollback;
        r = sd_bus_message_exit_container(message);
        if (r < 0)
                goto rollback;

        for (size_t i = 0; i < n; i++) {
                if (pending[i].add_ref) {
                        r = bus_unit_add_ref(pending[i].unit, message);
                        if (r < 0)
                                goto rollback;
                        pending[i].ref_added = true;
                }
        }
        for (size_t i = 0; i < n; i++) {
                /* Only activate the auxiliary service when the trigger fires. */
                Unit *trigger = pending[0].unit;
                if (i > 0 && (streq_ptr(trigger->timer_unit, pending[i].unit->name) ||
                              streq_ptr(trigger->socket_service, pending[i].unit->name) ||
                              streq_ptr(trigger->path_unit, pending[i].unit->name)))
                        continue;
                pending[i].job = job_new(m, pending[i].unit, JOB_START);
                if (!pending[i].job) {
                        r = -ENOMEM;
                        goto rollback;
                }
        }
        if (STR_IN_SET(mode, "triggering", "isolate")) {
                r = sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid transient start mode %s.", mode);
                goto rollback;
        }
        job_set_mode(pending[0].job, mode);

        /* Publish only after every unit and job has been prepared. */
        for (size_t i = 0; i < n; i++)
                bus_unit_new(pending[i].unit);
        for (size_t i = 0; i < n; i++)
                if (pending[i].job)
                        job_install(pending[i].job);
        for (size_t i = 1; i < n; i++)
                if (pending[i].job)
                        manager_queue_job(m, pending[i].job);
        manager_queue_job(m, pending[0].unit->job);
        return sd_bus_reply_method_return(message, "o", pending[0].unit->job->path);

rollback:
        for (size_t i = 0; i < n; i++) {
                Unit *u = pending[i].unit;
                if (!u)
                        continue;
                job_free(pending[i].job);
                if (pending[i].ref_added)
                        (void) bus_unit_remove_ref(u, message);
                u->was_referenced = pending[i].was_referenced;
                u->stdin_fd = safe_close(u->stdin_fd);
                u->stdout_fd = safe_close(u->stdout_fd);
                u->stderr_fd = safe_close(u->stderr_fd);
                u->collect_inactive_or_failed = false;
                u->transient = false;
                unit_reset_config(u);
                u->load_state = pending[i].previous_state;
        }
        return r;
}
