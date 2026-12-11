/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alloc-util.h"
#include "chase.h"
#include "dirent-util.h"
#include "env-util.h"
#include "fs-util.h"
#include "manager.h"
#include "fd-util.h"
#include "format-util.h"
#include "log.h"
#include "mkdir.h"
#include "path-util.h"
#include "stat-util.h"
#include "set.h"
#include "string-util.h"
#include "strv.h"
#include "unit-def.h"
#include "user-util.h"
#include "user-util-lite.h"
#include "unit-name.h"

void command_free(Command *c) {
        while (c) {
                Command *next = c->next;
                free(c->path);
                strv_free(c->argv);
                free(c);
                c = next;
        }
}

static void dependency_free(Dependency *d) {
        while (d) {
                Dependency *next = d->next;
                free(d->name);
                free(d);
                d = next;
        }
}

void socket_listen_free(SocketListen *s) {
        while (s) {
                SocketListen *next = s->next;
                free(s->kind);
                free(s->address);
                sd_event_source_disable_unref(s->source);
                if (s->fd >= 0)
                        close(s->fd);
                free(s);
                s = next;
        }
}

static void path_spec_free(PathSpec *p) {
        while (p) {
                PathSpec *next = p->next;
                free(p->kind);
                free(p->path);
                free(p);
                p = next;
        }
}

static void unit_condition_free(UnitCondition *c) {
        while (c) {
                UnitCondition *next = c->next;
                free(c->kind);
                free(c->argument);
                free(c);
                c = next;
        }
}

static void timer_spec_free(TimerSpec *t) {
        while (t) {
                TimerSpec *next = t->next;
                free(t->kind);
                free(t->value);
                calendar_spec_free(t->calendar);
                free(t);
                t = next;
        }
}

void unit_free(Unit *u) {
        if (!u)
                return;

        free(u->name);
        free(u->bus_path);
        sd_bus_track_unref(u->refs);
        free(u->substate);
        free(u->description);
        free(u->fragment_path);
        strv_free(u->dropin_paths);
        strv_free(u->documentation);
        strv_free(u->aliases);
        strv_free(u->wanted_by);
        strv_free(u->required_by);
        strv_free(u->also);
        free(u->default_instance);
        free(u->load_error);
        free(u->result);
        command_free(u->executing_chain);
        socket_listen_free(u->bound_before_reload);
        free(u->status_text);
        dependency_free(u->dependencies);
        free(u->pid_file);
        free(u->working_directory);
        strv_free(u->environment);
        strv_free(u->environment_files);
        strv_free(u->pass_environment);
        strv_free(u->unset_environment);
        strv_free(u->exec_search_path);
        free(u->user);
        free(u->group);
        free(u->bus_name);
        free(u->standard_error);
        unit_condition_free(u->conditions);
        sd_bus_slot_unref(u->bus_name_slot);
        strv_free(u->sockets);
        for (CommandPhase p = 0; p < _PHASE_MAX; p++)
                command_free(u->commands[p]);
        sd_event_source_disable_unref(u->child_source);
        sd_event_source_disable_unref(u->main_child_source);
        safe_close(u->main_exec_fd);
        sd_event_source_disable_unref(u->timeout_source);
        sd_event_source_disable_unref(u->exec_source);
        sd_event_source_disable_unref(u->poll_source);
        sd_event_source_disable_unref(u->timer_source_real);
        sd_event_source_disable_unref(u->timer_source_monotonic);
        sd_event_source_disable_unref(u->path_source);
        safe_close(u->path_inotify_fd);
        safe_close(u->stdin_fd);
        safe_close(u->stdout_fd);
        safe_close(u->stderr_fd);
        if (u->exec_fd >= 0)
                close(u->exec_fd);
        socket_listen_free(u->listen);
        free(u->socket_service);
        timer_spec_free(u->timers);
        free(u->timer_unit);
        free(u->timer_stamp_path);
        path_spec_free(u->paths);
        free(u->path_unit);
        free(u);
}

Unit *unit_new(Manager *m, const char *name) {
        Unit *u;

        u = new0(Unit, 1);
        if (!u)
                return NULL;

        *u = (Unit) {
                .manager = m,
                .name = strdup(name),
                .bus_path = unit_dbus_path_from_name(name),
                .type = unit_name_to_type(name),
                .load_state = UNIT_STUB,
                .active_state = UNIT_INACTIVE,
                .substate = strdup("dead"),
                .result = strdup("success"),
                .default_dependencies = true,
                .condition_result = true,
                .kill_signal = SIGTERM,
                .final_kill_signal = SIGKILL,
                .send_sigkill = true,
                .timeout_start_usec = 90 * USEC_PER_SEC,
                .timeout_stop_usec = 90 * USEC_PER_SEC,
                .restart_usec = 100 * USEC_PER_MSEC,
                .restart_interval_usec = 10 * USEC_PER_SEC,
                .restart_burst = 5,
                .exec_fd = -EBADF,
                .main_exec_fd = -EBADF,
                .path_inotify_fd = -EBADF,
                .stdin_fd = -EBADF,
                .stdout_fd = -EBADF,
                .stderr_fd = -EBADF,
                .socket_mode = 0666,
                .backlog = SOMAXCONN,
                .timer_accuracy_usec = USEC_PER_SEC,
                .timer_remain_after_elapse = true,
                .path_directory_mode = 0755,
        };
        if (!u->name || !u->bus_path || !u->substate || !u->result) {
                unit_free(u);
                return NULL;
        }

        u->next = m->units;
        m->units = u;
        return u;
}

void unit_reset_config(Unit *u) {
        /* Transient configuration lives in memory only (unit_make_transient);
         * a reload keeps it, like upstream's MANAGER_IS_RELOADING check. */
        if (u->transient)
                return;
        u->description = mfree(u->description);
        strv_free(u->documentation);
        u->documentation = NULL;
        strv_free(u->dropin_paths);
        u->dropin_paths = NULL;
        dependency_free(u->dependencies);
        u->dependencies = NULL;
        u->pid_file = mfree(u->pid_file);
        u->working_directory = mfree(u->working_directory);
        strv_free(u->environment);
        u->environment = NULL;
        strv_free(u->environment_files);
        u->environment_files = NULL;
        strv_free(u->pass_environment);
        u->pass_environment = NULL;
        strv_free(u->unset_environment);
        u->unset_environment = NULL;
        strv_free(u->exec_search_path);
        u->exec_search_path = NULL;
        u->user = mfree(u->user);
        u->group = mfree(u->group);
        u->bus_name = mfree(u->bus_name);
        u->standard_error = mfree(u->standard_error);
        unit_condition_free(u->conditions);
        u->conditions = NULL;
        u->aliases = strv_free(u->aliases);
        u->wanted_by = strv_free(u->wanted_by);
        u->required_by = strv_free(u->required_by);
        u->also = strv_free(u->also);
        u->default_instance = mfree(u->default_instance);
        u->sockets = strv_free(u->sockets);
        u->sockets_set = false;
        if (u->running_command && !u->executing_chain)
                u->executing_chain = TAKE_PTR(u->commands[u->running_phase]);
        for (CommandPhase p = 0; p < _PHASE_MAX; p++) {
                command_free(u->commands[p]);
                u->commands[p] = NULL;
        }
        u->remain_after_exit = false;
        u->refuse_manual_start = false;
        u->refuse_manual_stop = false;
        u->default_dependencies = true;
        u->service_kind = SERVICE_SIMPLE;
        u->restart_policy = RESTART_NO;
        u->kill_mode = KILL_CONTROL_GROUP;
        u->kill_signal = SIGTERM;
        u->restart_kill_signal = 0;
        u->final_kill_signal = SIGKILL;
        u->send_sigkill = true;
        u->send_sighup = false;
        u->same_pgrp = false;
        u->timeout_start_usec = 90 * USEC_PER_SEC;
        u->timeout_stop_usec = 90 * USEC_PER_SEC;
        u->restart_usec = 100 * USEC_PER_MSEC;
        u->restart_interval_usec = 10 * USEC_PER_SEC;
        u->restart_burst = 5;
        u->working_directory_missing_ok = false;
        u->load_error = mfree(u->load_error);
        u->notify_access = NOTIFY_NONE;
        u->timer_remain_after_elapse = true;
        u->timer_persistent = false;
        u->timer_accuracy_usec = USEC_PER_SEC;
        u->timer_random_usec = 0;
        u->path_make_directory = false;
        u->path_directory_mode = 0755;
        u->socket_service = mfree(u->socket_service);
        u->activated_service = NULL;
        /* Keep the live endpoints and their accept queues until the next stop. */
        if (u->type == UNIT_SOCKET && u->active_state == UNIT_ACTIVE && !u->bound_before_reload)
                u->bound_before_reload = TAKE_PTR(u->listen);
        socket_listen_free(u->listen);
        u->listen = NULL;
        timer_spec_free(u->timers);
        u->timers = NULL;
        u->timer_unit = mfree(u->timer_unit);
        u->timer_stamp_path = mfree(u->timer_stamp_path);
        path_spec_free(u->paths);
        u->paths = NULL;
        u->path_unit = mfree(u->path_unit);
}

/* unit_make_transient()/unit_load() for UNIT_STUB transient units in the
 * pinned src/core/unit.c: no fragment file, configuration comes from the
 * StartTransientUnit properties, defaults are filled in after parsing. */
int unit_make_transient(Unit *u) {
        unit_reset_config(u);
        u->fragment_path = mfree(u->fragment_path);
        u->load_error = mfree(u->load_error);
        u->transient = true;
        u->load_state = UNIT_STUB;
        return 0;
}

int unit_load_transient(Unit *u) {
        int r;

        /* Transient Exec* values arrive verbatim over D-Bus
         * (bus_set_transient_exec_command in the pinned src/core/dbus-execute.c);
         * % specifiers are only expanded for unit-file settings. */
        /* Same post-load rules as unit_load() in config.c for the settings a
         * transient unit can carry. */
        if (u->type == UNIT_SERVICE && !u->commands[PHASE_START]) {
                u->load_state = UNIT_BAD_SETTING;
                u->load_error = strdup("Service has no ExecStart= setting");
                return -ENOEXEC;
        }
        if (u->type == UNIT_SERVICE && u->service_kind == SERVICE_NOTIFY &&
            u->notify_access == NOTIFY_NONE)
                u->notify_access = NOTIFY_MAIN;
        if (u->type == UNIT_SERVICE && u->service_kind == SERVICE_DBUS && !u->bus_name) {
                u->load_state = UNIT_BAD_SETTING;
                u->load_error = strdup("Service has no BusName= setting");
                return -ENOEXEC;
        }
        if (u->type == UNIT_SOCKET && !u->listen) {
                u->load_state = UNIT_BAD_SETTING;
                u->load_error = strdup("Socket has no Listen= setting");
                return -ENOEXEC;
        }
        if (u->type == UNIT_SOCKET && !u->socket_service) {
                _cleanup_free_ char *service = NULL;
                r = unit_name_change_suffix(u->name, ".service", &service);
                if (r < 0)
                        return r;
                u->socket_service = TAKE_PTR(service);
        }
        if (u->type == UNIT_SOCKET) {
                r = unit_add_dependency(u, DEP_BEFORE, u->socket_service);
                if (r < 0)
                        return r;
        }
        if (u->type == UNIT_TIMER && !u->timers) {
                u->load_state = UNIT_BAD_SETTING;
                u->load_error = strdup("Timer has no On*= setting");
                return -ENOEXEC;
        }
        if (u->type == UNIT_TIMER && !u->timer_unit) {
                _cleanup_free_ char *service = NULL;
                r = unit_name_change_suffix(u->name, ".service", &service);
                if (r < 0)
                        return r;
                u->timer_unit = TAKE_PTR(service);
        }
        if (u->type == UNIT_PATH && !u->paths) {
                u->load_state = UNIT_BAD_SETTING;
                u->load_error = strdup("Path has no Path*= setting");
                return -ENOEXEC;
        }
        if (u->type == UNIT_PATH && !u->path_unit) {
                _cleanup_free_ char *service = NULL;
                r = unit_name_change_suffix(u->name, ".service", &service);
                if (r < 0)
                        return r;
                u->path_unit = TAKE_PTR(service);
        }
        u->load_state = UNIT_LOADED;
        u->need_daemon_reload = false;
        return 0;
}

int unit_add_dependency(Unit *u, DependencyKind kind, const char *name) {
        Dependency *d;

        if (!unit_name_is_valid(name, UNIT_NAME_ANY))
                return -EINVAL;
        if (streq(u->name, name))
                return 0;

        for (d = u->dependencies; d; d = d->next)
                if (d->kind == kind && streq(d->name, name))
                        return 0;

        d = new0(Dependency, 1);
        if (!d)
                return -ENOMEM;
        d->name = strdup(name);
        if (!d->name) {
                free(d);
                return -ENOMEM;
        }
        d->kind = kind;
        d->next = u->dependencies;
        u->dependencies = d;
        return 0;
}

static DependencyKind inverse_dependency(DependencyKind kind) {
        switch (kind) {
        case DEP_REQUIRES: return DEP_WANTS;
        case DEP_WANTS: return DEP_REQUIRES;
        case DEP_CONFLICTS: return DEP_CONFLICTS;
        case DEP_BEFORE: return DEP_AFTER;
        case DEP_AFTER: return DEP_BEFORE;
        case DEP_PART_OF: return DEP_PART_OF;
        case DEP_BINDS_TO: return DEP_BINDS_TO;
        default: return _DEP_MAX;
        }
}

char **unit_dependencies(Unit *u, DependencyKind kind) {
        char **ret = NULL;

        for (Dependency *d = u->dependencies; d; d = d->next)
                if (d->kind == kind && strv_extend(&ret, d->name) < 0)
                        return strv_free(ret);
        return ret;
}

char **unit_inverse_dependencies(Unit *u, DependencyKind kind) {
        char **ret = NULL;
        DependencyKind wanted = inverse_dependency(kind);

        for (Unit *other = u->manager->units; other; other = other->next) {
                if (other == u)
                        continue;
                for (Dependency *d = other->dependencies; d; d = d->next)
                        if (d->kind == wanted && streq(d->name, u->name)) {
                                if (strv_extend(&ret, other->name) < 0)
                                        return strv_free(ret);
                                break;
                        }
        }
        return ret;
}

const char *service_kind_to_string(ServiceKind kind) {
        static const char *const names[] = {
                [SERVICE_SIMPLE] = "simple",
                [SERVICE_EXEC] = "exec",
                [SERVICE_FORKING] = "forking",
                [SERVICE_NOTIFY] = "notify",
                [SERVICE_ONESHOT] = "oneshot",
                [SERVICE_DBUS] = "dbus",
        };
        return kind < ELEMENTSOF(names) ? names[kind] : "simple";
}

const char *restart_policy_to_string(RestartPolicy policy) {
        static const char *const names[] = {
                [RESTART_NO] = "no",
                [RESTART_ON_SUCCESS] = "on-success",
                [RESTART_ON_FAILURE] = "on-failure",
                [RESTART_ON_ABNORMAL] = "on-abnormal",
                [RESTART_ON_WATCHDOG] = "on-watchdog",
                [RESTART_ON_ABORT] = "on-abort",
                [RESTART_ALWAYS] = "always",
        };
        return policy < ELEMENTSOF(names) ? names[policy] : "no";
}

/* kill_mode_table/kill_whom_table in the pinned src/core/kill.c. */
const char *kill_mode_to_string(KillMode mode) {
        static const char *const names[] = {
                [KILL_CONTROL_GROUP] = "control-group",
                [KILL_PROCESS] = "process",
                [KILL_MIXED] = "mixed",
                [KILL_NONE] = "none",
        };
        return mode >= 0 && mode < (KillMode) ELEMENTSOF(names) ? names[mode] : "control-group";
}

KillMode kill_mode_from_string(const char *s) {
        static const struct { const char *name; KillMode mode; } table[] = {
                { "control-group", KILL_CONTROL_GROUP }, { "process", KILL_PROCESS },
                { "mixed", KILL_MIXED }, { "none", KILL_NONE },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq_ptr(s, table[i].name))
                        return table[i].mode;
        return _KILL_MODE_INVALID;
}

KillWhom kill_whom_from_string(const char *s) {
        static const struct { const char *name; KillWhom whom; } table[] = {
                { "main", KILL_MAIN }, { "control", KILL_CONTROL }, { "all", KILL_ALL },
                { "main-fail", KILL_MAIN_FAIL }, { "control-fail", KILL_CONTROL_FAIL },
                { "all-fail", KILL_ALL_FAIL },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq_ptr(s, table[i].name))
                        return table[i].whom;
        return _KILL_WHOM_INVALID;
}

const char *dependency_kind_to_string(DependencyKind kind) {
        static const char *const names[] = {
                [DEP_REQUIRES] = "Requires",
                [DEP_WANTS] = "Wants",
                [DEP_CONFLICTS] = "Conflicts",
                [DEP_BEFORE] = "Before",
                [DEP_AFTER] = "After",
                [DEP_PART_OF] = "PartOf",
                [DEP_BINDS_TO] = "BindsTo",
        };
        return kind < ELEMENTSOF(names) ? names[kind] : "";
}

int unit_specifier_printf(Unit *u, const char *format, size_t max_length, char **ret) {
        _cleanup_free_ char *result = NULL;
        size_t n = 0;

        if (!GREEDY_REALLOC(result, strlen(format) + 1))
                return -ENOMEM;
        for (const char *p = format; *p; p++) {
                _cleanup_free_ char *value = NULL;
                const char *replacement = NULL;
                int r;

                if (*p != '%') {
                        result[n++] = *p;
                        continue;
                }
                p++;
                if (!*p) {
                        result[n++] = '%';
                        break;
                }
                if (*p == '%') {
                        result[n++] = '%';
                        continue;
                }
                switch (*p) {
                case 'n':
                        replacement = u->name;
                        break;
                case 'p':
                        r = unit_name_to_prefix(u->name, &value);
                        if (r < 0)
                                return r;
                        replacement = value;
                        break;
                case 'N':
                        r = unit_name_to_prefix_and_instance(u->name, &value);
                        if (r < 0)
                                return r;
                        replacement = value;
                        break;
                case 'i':
                        if (unit_name_to_instance(u->name, &value) < 0)
                                return -EINVAL;
                        replacement = strempty(value);
                        break;
                case 'j': {
                        _cleanup_free_ char *prefix = NULL;
                        r = unit_name_to_prefix(u->name, &prefix);
                        if (r < 0)
                                return r;
                        const char *dash = strrchr(prefix, '-');
                        replacement = dash ? dash + 1 : prefix;
                        value = strdup(replacement);
                        if (!value)
                                return -ENOMEM;
                        replacement = value;
                        break;
                }
                case 't':
                        replacement = u->manager->runtime_root;
                        break;
                case 'h': {
                        /* systemd.unit(5): %h/%U/%G resolve against the user
                         * the unit runs as (User=), not the manager itself. */
                        _cleanup_free_ struct passwd *pw = NULL;
                        if (u->user)
                                (void) lite_getpwnam(u->user, &pw);
                        else
                                (void) lite_getpwuid(geteuid(), &pw);
                        if (u->user && !pw)
                                return -ENOENT;
                        replacement = (pw && pw->pw_dir) ? pw->pw_dir : "/root";
                        break;
                }
                case 'U': {
                        uid_t uid = geteuid();
                        if (u->user) {
                                _cleanup_free_ struct passwd *pw = NULL;
                                (void) lite_getpwnam(u->user, &pw);
                                if (!pw)
                                        return -ENOENT;
                                uid = pw->pw_uid;
                        }
                        if (asprintf(&value, UID_FMT, uid) < 0)
                                return -ENOMEM;
                        replacement = value;
                        break;
                }
                case 'G': {
                        gid_t gid = getegid();
                        if (u->user) {
                                _cleanup_free_ struct passwd *pw = NULL;
                                (void) lite_getpwnam(u->user, &pw);
                                if (!pw)
                                        return -ENOENT;
                                gid = pw->pw_gid;
                        }
                        if (asprintf(&value, GID_FMT, gid) < 0)
                                return -ENOMEM;
                        replacement = value;
                        break;
                }
                default:
                        return -EBADSLT;
                }
                if (!GREEDY_REALLOC(result, n + strlen(replacement) + 2))
                        return -ENOMEM;
                stpcpy(result + n, replacement);
                n += strlen(replacement);
                if (n > max_length)
                        return -ENAMETOOLONG;
        }
        result[n] = 0;
        *ret = TAKE_PTR(result);
        return 0;
}

static bool unit_has_install_info(Unit *u) {
        return !strv_isempty(u->aliases) || !strv_isempty(u->wanted_by) ||
               !strv_isempty(u->required_by) || !strv_isempty(u->also);
}

static bool link_points_to_unit(const char *link, const char *fragment) {
        _cleanup_free_ char *target = NULL;

        if (readlink_malloc(link, &target) < 0)
                return false;
        if (path_equal(target, fragment))
                return true;
        if (!path_is_absolute(target)) {
                _cleanup_free_ char *parent = NULL, *absolute = NULL;
                if (path_extract_directory(link, &parent) < 0)
                        return false;
                absolute = path_make_absolute(target, parent);
                return absolute && path_equal_or_inode_same(absolute, fragment, 0);
        }
        return path_equal_or_inode_same(target, fragment, 0);
}

/* Instances and their aliases may all point at the same template fragment.
 * The part from '@' onwards includes both the instance and the unit suffix. */
static bool install_instance_matches(Unit *u, const char *name) {
        if (!unit_name_is_valid(u->name, UNIT_NAME_INSTANCE))
                return true;
        return streq_ptr(strchr(u->name, '@'), strchr(name, '@'));
}

static int unit_enabled_state(Unit *u, bool *persistent, bool *runtime) {
        _cleanup_free_ char *fragment = NULL;
        int r;

        *persistent = *runtime = false;
        r = chase(u->fragment_path, NULL, 0, &fragment, NULL);
        if (r < 0)
                return r;

        STRV_FOREACH(dir, u->manager->unit_paths) {
                _cleanup_closedir_ DIR *d = opendir(*dir);
                bool is_runtime = path_startswith(*dir, "/run") ||
                                  (u->manager->user_mode && path_startswith(*dir, u->manager->runtime_root));

                if (!d)
                        continue;
                FOREACH_DIRENT(de, d, break) {
                        _cleanup_free_ char *path = path_join(*dir, de->d_name);
                        const char *suffix;
                        if (!path)
                                return -ENOMEM;
                        if (streq(de->d_name, u->name) && is_symlink(path) > 0 &&
                            link_points_to_unit(path, fragment)) {
                                if (is_runtime)
                                        *runtime = true;
                                else
                                        *persistent = true;
                        }

                        suffix = strrchr(de->d_name, '.');
                        if (!STRPTR_IN_SET(suffix, ".wants", ".requires"))
                                continue;
                        _cleanup_closedir_ DIR *wants = opendir(path);
                        if (!wants)
                                continue;
                        FOREACH_DIRENT(we, wants, break) {
                                _cleanup_free_ char *link = NULL;
                                if (!unit_name_is_valid(we->d_name, UNIT_NAME_ANY))
                                        continue;
                                link = path_join(path, we->d_name);
                                if (!link)
                                        return -ENOMEM;
                                if (install_instance_matches(u, we->d_name) && link_points_to_unit(link, fragment)) {
                                        if (is_runtime)
                                                *runtime = true;
                                        else
                                                *persistent = true;
                                }
                        }
                }
        }
        return 0;
}

int unit_file_state(Unit *u, char **ret) {
        const char *state;
        bool persistent = false, runtime = false;

        if (u->transient)
                state = "transient";
        else if (u->load_state == UNIT_MASKED)
                state = "masked";
        else if (u->load_state == UNIT_NOT_FOUND || !u->fragment_path)
                state = "not-found";
        else {
                (void) unit_enabled_state(u, &persistent, &runtime);
                if (persistent)
                        state = "enabled";
                else if (runtime)
                        state = "enabled-runtime";
                else if (unit_has_install_info(u))
                        state = "disabled";
                else
                        state = "static";
        }
        return free_and_strdup(ret, state);
}

void unit_file_changes_free(UnitFileChange *changes, size_t n) {
        for (size_t i = 0; i < n; i++) {
                free(changes[i].type);
                free(changes[i].path);
                free(changes[i].source);
        }
        free(changes);
}

static int unit_file_change_add(UnitFileChange **changes, size_t *n,
                                const char *type, const char *path, const char *source) {
        if (!GREEDY_REALLOC(*changes, *n + 1))
                return -ENOMEM;
        UnitFileChange *c = &(*changes)[(*n)++];
        *c = (UnitFileChange) {
                .type = strdup(type),
                .path = strdup(path),
                .source = source ? strdup(source) : NULL,
        };
        if (!c->type || !c->path || (source && !c->source)) {
                free(c->type);
                free(c->path);
                free(c->source);
                (*n)--;
                return -ENOMEM;
        }
        return 0;
}

static int install_link(const char *source, const char *path, bool force,
                        UnitFileChange **changes, size_t *n) {
        int r;

        r = mkdir_parents(path, 0755);
        if (r < 0 && r != -EEXIST)
                return r;
        if (symlink(source, path) >= 0)
                return unit_file_change_add(changes, n, "symlink", path, source);
        if (errno != EEXIST)
                return -errno;
        if (link_points_to_unit(path, source))
                return 0;
        if (!force || is_symlink(path) <= 0)
                return -EEXIST;
        r = symlink_atomic(source, path);
        if (r < 0)
                return r;
        r = unit_file_change_add(changes, n, "unlink", path, NULL);
        if (r < 0)
                return r;
        return unit_file_change_add(changes, n, "symlink", path, source);
}

char *manager_unit_config_path(Manager *m, bool runtime) {
        if (runtime)
                return path_join(m->runtime_root, m->user_mode ? "systemd/user" : "systemd/system");
        return strdup(m->unit_paths[0]);
}

static int enable_one_unit(Manager *m, Unit *u, const char *config, bool force, Set **visited,
                           bool *install_info, UnitFileChange **changes, size_t *n) {
        _cleanup_free_ char *source = NULL;
        int r;

        r = set_put_strdup(visited, u->name);
        if (r <= 0)
                return r;
        if (u->load_state == UNIT_MASKED)
                return -ERFKILL;
        if (u->load_state != UNIT_LOADED)
                return -ENOENT;
        r = chase(u->fragment_path, NULL, 0, &source, NULL);
        if (r < 0)
                return r;

        if (unit_has_install_info(u))
                *install_info = true;

        bool in_search_path = false;
        STRV_FOREACH(dir, m->unit_paths)
                if (path_startswith(source, *dir)) {
                        in_search_path = true;
                        break;
                }
        if (!in_search_path) {
                _cleanup_free_ char *link = path_join(config, u->name);
                if (!link)
                        return -ENOMEM;
                r = install_link(source, link, force, changes, n);
                if (r < 0)
                        return r;
                source = mfree(source);
                source = strdup(link);
                if (!source)
                        return -ENOMEM;
        }

        STRV_FOREACH(alias, u->aliases) {
                _cleanup_free_ char *name = NULL, *path = NULL;
                r = unit_specifier_printf(u, *alias, UNIT_NAME_MAX, &name);
                if (r < 0)
                        return r;
                if (!unit_name_is_valid(name, UNIT_NAME_PLAIN|UNIT_NAME_INSTANCE) ||
                    unit_name_to_type(name) != u->type)
                        return -EINVAL;
                path = path_join(config, name);
                if (!path)
                        return -ENOMEM;
                r = install_link(source, path, force, changes, n);
                if (r < 0)
                        return r;
        }

        for (unsigned kind = 0; kind < 2; kind++) {
                char **targets = kind == 0 ? u->wanted_by : u->required_by;
                const char *suffix = kind == 0 ? ".wants" : ".requires";
                STRV_FOREACH(target, targets) {
                        _cleanup_free_ char *name = NULL, *dir = NULL, *path = NULL;
                        r = unit_specifier_printf(u, *target, UNIT_NAME_MAX, &name);
                        if (r < 0)
                                return r;
                        if (!unit_name_is_valid(name, UNIT_NAME_ANY))
                                return -EINVAL;
                        dir = strjoin(config, "/", name, suffix);
                        path = path_join(dir, u->name);
                        if (!dir || !path)
                                return -ENOMEM;
                        r = install_link(source, path, true, changes, n);
                        if (r < 0)
                                return r;
                }
        }

        STRV_FOREACH(also, u->also) {
                Unit *other = manager_load_unit(m, *also);
                if (!other)
                        return -EINVAL;
                r = enable_one_unit(m, other, config, force, visited, install_info, changes, n);
                if (r < 0)
                        return r;
        }
        return 0;
}

int manager_enable_unit_files(Manager *m, char **files, bool runtime, bool force,
                              bool *ret_install_info, UnitFileChange **ret_changes, size_t *ret_n) {
        _cleanup_free_ char *config = NULL;
        _cleanup_set_free_ Set *visited = NULL;
        UnitFileChange *changes = NULL;
        size_t n = 0;
        bool install_info = false;
        int r;

        config = manager_unit_config_path(m, runtime);
        if (!config)
                return -ENOMEM;
        STRV_FOREACH(file, files) {
                _cleanup_free_ char *base = NULL;
                Unit *u;
                if (path_is_absolute(*file)) {
                        r = path_extract_filename(*file, &base);
                        if (r < 0)
                                goto fail;
                        u = unit_new(m, base);
                        if (!u)
                                return -ENOMEM;
                        u->fragment_path = strdup(*file);
                        if (!u->fragment_path)
                                return -ENOMEM;
                        u->load_state = UNIT_STUB;
                        r = unit_load(u);
                        if (r < 0)
                                goto fail;
                } else {
                        u = manager_load_unit(m, *file);
                        if (!u)
                                return -EINVAL;
                }
                r = enable_one_unit(m, u, config, force, &visited, &install_info, &changes, &n);
                if (r < 0)
                        goto fail;
        }
        *ret_install_info = install_info;
        *ret_changes = changes;
        *ret_n = n;
        return 0;
fail:
        unit_file_changes_free(changes, n);
        return r;
}

/* Only remove links in the selected installation layer. Other search paths
 * supply fragments and vendor defaults, even if they are writable. */
static int remove_install_links(Unit *u, const char *dir, bool dependency_dir,
                                UnitFileChange **changes, size_t *n) {
        _cleanup_closedir_ DIR *d = NULL;
        int r;

        d = opendir(dir);
        if (!d)
                return errno == ENOENT ? 0 : -errno;
        FOREACH_DIRENT(de, d, return -errno) {
                _cleanup_free_ char *path = path_join(dir, de->d_name);
                if (!path)
                        return -ENOMEM;
                if (!dependency_dir && STRPTR_IN_SET(strrchr(de->d_name, '.'), ".wants", ".requires")) {
                        struct stat st;
                        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0)
                                return -errno;
                        if (S_ISDIR(st.st_mode)) {
                                r = remove_install_links(u, path, true, changes, n);
                                if (r < 0)
                                        return r;
                        }
                        continue;
                }
                if (!unit_name_is_valid(de->d_name, UNIT_NAME_ANY) || is_symlink(path) <= 0)
                        continue;
                if (!install_instance_matches(u, de->d_name))
                        continue;
                if (!(dependency_dir && streq(de->d_name, u->name)) &&
                    !(u->fragment_path && u->load_state != UNIT_MASKED &&
                      link_points_to_unit(path, u->fragment_path)))
                        continue;
                if (unlink(path) < 0)
                        return -errno;
                r = unit_file_change_add(changes, n, "unlink", path, NULL);
                if (r < 0)
                        return r;
        }
        return 0;
}

static int disable_one_unit(Manager *m, Unit *u, const char *config, Set **visited,
                            bool *install_info, UnitFileChange **changes, size_t *n) {
        int r = set_put_strdup(visited, u->name);
        if (r <= 0)
                return r;

        *install_info |= unit_has_install_info(u);
        STRV_FOREACH(name, u->also) {
                Unit *other = manager_load_unit(m, *name);
                if (!other)
                        return -EINVAL;
                r = disable_one_unit(m, other, config, visited, install_info, changes, n);
                if (r < 0)
                        return r;
        }
        return remove_install_links(u, config, false, changes, n);
}

int manager_disable_unit_files(Manager *m, char **files, bool runtime,
                               bool *ret_install_info, UnitFileChange **ret_changes, size_t *ret_n) {
        _cleanup_free_ char *config = manager_unit_config_path(m, runtime);
        _cleanup_set_free_ Set *visited = NULL;
        UnitFileChange *changes = NULL;
        size_t n = 0;
        bool install_info = false;
        int r;

        if (!config)
                return -ENOMEM;
        STRV_FOREACH(file, files) {
                _cleanup_free_ char *base = NULL;
                Unit *u;
                r = path_extract_filename(*file, &base);
                if (r < 0)
                        goto fail;
                u = manager_load_unit(m, base);
                if (!u) {
                        r = -EINVAL;
                        goto fail;
                }
                r = disable_one_unit(m, u, config, &visited, &install_info, &changes, &n);
                if (r < 0)
                        goto fail;
        }
        *ret_changes = changes;
        *ret_n = n;
        if (ret_install_info)
                *ret_install_info = install_info;
        return 0;
fail:
        unit_file_changes_free(changes, n);
        return r;
}
