/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <limits.h>
#include <fnmatch.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alloc-util.h"
#include "chase.h"
#include "conf-files.h"
#include "fd-util.h"
#include "fileio.h"
#include "dirent-util.h"
#include "env-util.h"
#include "fd-util.h"
#include "format-util.h"
#include "fs-util.h"
#include "log.h"
#include "manager.h"
#include "mkdir.h"
#include "path-util.h"
#include "set.h"
#include "specifier.h"
#include "stat-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-def.h"
#include "unit-name.h"
#include "user-util-lite.h"
#include "user-util.h"

Command* command_free(Command *c) {
        while (c) {
                Command *next = c->next;
                free(c->path);
                strv_free(c->argv);
                free(c);
                c = next;
        }
        return NULL;
}

static Dependency* dependency_free(Dependency *d) {
        while (d) {
                Dependency *next = d->next;
                free(d->name);
                free(d);
                d = next;
        }
        return NULL;
}

SocketListen* socket_listen_free(SocketListen *s) {
        while (s) {
                SocketListen *next = s->next;
                while (s->links) {
                        SocketLink *link = s->links;
                        s->links = link->next;
                        free(link->path);
                        free(link);
                }
                free(s->kind);
                free(s->address);
                sd_event_source_disable_unref(s->source);
                safe_close(s->fd);
                free(s);
                s = next;
        }
        return NULL;
}

PathSpec* path_spec_free(PathSpec *p) {
        while (p) {
                PathSpec *next = p->next;
                free(p->kind);
                free(p->path);
                free(p);
                p = next;
        }
        return NULL;
}

static UnitCondition* unit_condition_free(UnitCondition *c) {
        while (c) {
                UnitCondition *next = c->next;
                free(c->kind);
                free(c->argument);
                free(c);
                c = next;
        }
        return NULL;
}

TimerSpec* timer_spec_free(TimerSpec *t) {
        while (t) {
                TimerSpec *next = t->next;
                free(t->kind);
                free(t->value);
                calendar_spec_free(t->calendar);
                free(t);
                t = next;
        }
        return NULL;
}

Unit* unit_free(Unit *u) {
        if (!u)
                return NULL;

        if (u->name)
                hashmap_remove_value(u->manager->units_by_name, u->name, u);
        hashmap_remove_value(u->manager->units_by_pid, PID_TO_PTR(u->main_pid), u);
        hashmap_remove_value(u->manager->units_by_pid, PID_TO_PTR(u->control_pid), u);
        free(u->name);
        free(u->bus_path);
        sd_bus_track_unref(u->refs);
        free(u->substate);
        free(u->description);
        free(u->slice);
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
        strv_free(u->supplementary_groups);
        rlimit_free_all(u->limits);
        free(u->bus_name);
        free(u->standard_input);
        free(u->standard_output);
        free(u->standard_error);
        strv_free(u->symlinks);
        free(u->socket_user);
        free(u->socket_group);
        free(u->failure_mode);
        free(u->success_mode);
        strv_free(u->state_directories);
        strv_free(u->cache_directories);
        strv_free(u->logs_directories);
        strv_free(u->runtime_directories);
        strv_free(u->created_directories);
        safe_close(u->connection_fd);
        unit_condition_free(u->conditions);
        bus_unit_unwatch_name(u);
        strv_free(u->sockets);
        for (CommandPhase p = 0; p < _PHASE_MAX; p++)
                command_free(u->commands[p]);
        sd_event_source_disable_unref(u->child_source);
        sd_event_source_disable_unref(u->main_child_source);
        safe_close(u->main_exec_fd);
        sd_event_source_disable_unref(u->timeout_source);
        sd_event_source_disable_unref(u->supervision_source);
        sd_event_source_disable_unref(u->state_retry_source);
        sd_event_source_disable_unref(u->exec_source);
        sd_event_source_disable_unref(u->poll_source);
        sd_event_source_disable_unref(u->socket_retry_source);
        sd_event_source_disable_unref(u->timer_source_real);
        sd_event_source_disable_unref(u->timer_source_monotonic);
        sd_event_source_disable_unref(u->path_source);
        safe_close(u->path_inotify_fd);
        safe_close(u->stdin_fd);
        safe_close(u->stdout_fd);
        safe_close(u->stderr_fd);
        safe_close(u->exec_fd);
        socket_listen_free(u->listen);
        free(u->socket_service);
        free(u->connection_socket);
        free(u->connection_source);
        timer_spec_free(u->timers);
        free(u->timer_unit);
        free(u->timer_stamp_path);
        path_spec_free(u->paths);
        free(u->path_unit);
        return mfree(u);
}

static Unit* unit_alloc(Manager *m, const char *name) {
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
                .assert_result = true,
                .state_directory_mode = 0755,
                .cache_directory_mode = 0755,
                .logs_directory_mode = 0755,
                .kill_signal = SIGTERM,
                .watchdog_signal = SIGABRT,
                .runtime_max_usec = USEC_INFINITY,
                .job_timeout_usec = USEC_INFINITY,
                .restart_max_delay_usec = USEC_INFINITY,
                .reload_signal = SIGHUP,
                .final_kill_signal = SIGKILL,
                .send_sigkill = true,
                .max_connections = 64,
                .trigger_burst = UINT_MAX,
                .trigger_interval = 2 * USEC_PER_SEC,
                .timeout_start_usec = 90 * USEC_PER_SEC,
                .timeout_stop_usec = 90 * USEC_PER_SEC,
                .restart_usec = 100 * USEC_PER_MSEC,
                .restart_interval_usec = 10 * USEC_PER_SEC,
                .restart_burst = 5,
                .exec_fd = -EBADF,
                .main_exec_fd = -EBADF,
                .path_inotify_fd = -EBADF,
                .file_creation_mask = m->default_umask,
                .nice_level = INT_MAX,
                .runtime_directory_mode = 0755,
                .connection_fd = -EBADF,
                .stdin_fd = -EBADF,
                .stdout_fd = -EBADF,
                .stderr_fd = -EBADF,
                .socket_mode = 0666,
                .backlog = SOMAXCONN,
                .timer_accuracy_usec = USEC_PER_SEC,
                .timer_remain_after_elapse = true,
                .path_directory_mode = 0755,
        };
        if (!u->name || !u->bus_path || !u->substate || !u->result)
                return unit_free(u);

        return u;
}

Unit* unit_new(Manager *m, const char *name) {
        Unit *u = unit_alloc(m, name);
        if (!u)
                return NULL;
        if (hashmap_ensure_put(&m->units_by_name, &string_hash_ops, u->name, u) < 0)
                return unit_free(u);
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
        u->slice = mfree(u->slice);
        u->documentation = strv_free(u->documentation);
        u->dropin_paths = strv_free(u->dropin_paths);
        u->dependencies = dependency_free(u->dependencies);
        u->pid_file = mfree(u->pid_file);
        u->working_directory = mfree(u->working_directory);
        u->environment = strv_free(u->environment);
        u->environment_files = strv_free(u->environment_files);
        u->pass_environment = strv_free(u->pass_environment);
        u->unset_environment = strv_free(u->unset_environment);
        u->exec_search_path = strv_free(u->exec_search_path);
        u->user = mfree(u->user);
        u->group = mfree(u->group);
        u->supplementary_groups = strv_free(u->supplementary_groups);
        u->file_creation_mask = u->manager->default_umask;
        u->nice_level = INT_MAX;
        rlimit_free_all(u->limits);
        zero(u->limits);
        zero(u->soft_limit_set);
        u->bus_name = mfree(u->bus_name);
        u->standard_input = mfree(u->standard_input);
        u->standard_output = mfree(u->standard_output);
        u->standard_error = mfree(u->standard_error);
        u->runtime_directories = strv_free(u->runtime_directories);
        u->failure_mode = mfree(u->failure_mode);
        u->success_mode = mfree(u->success_mode);
        u->stop_when_unneeded = false;
        u->state_directories = strv_free(u->state_directories);
        u->cache_directories = strv_free(u->cache_directories);
        u->logs_directories = strv_free(u->logs_directories);
        u->state_directory_mode = u->cache_directory_mode = u->logs_directory_mode = 0755;
        u->preserve_runtime = u->preserve_on_restart = false;
        u->runtime_directory_mode = 0755;
        u->socket_user = mfree(u->socket_user);
        u->socket_group = mfree(u->socket_group);
        u->conditions = unit_condition_free(u->conditions);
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
                u->commands[p] = command_free(u->commands[p]);
        }
        u->remain_after_exit = false;
        u->refuse_manual_start = false;
        u->refuse_manual_stop = false;
        u->default_dependencies = true;
        u->service_kind = SERVICE_SIMPLE;
        u->restart_policy = RESTART_NO;
        u->success_exit = u->prevent_exit = u->force_exit = (ExitFilter) {};
        u->notify_reload = u->allow_isolate = u->ignore_on_isolate = false;
        u->kill_mode = KILL_CONTROL_GROUP;
        u->kill_signal = SIGTERM;
        u->reload_signal = SIGHUP;
        u->restart_kill_signal = 0;
        u->final_kill_signal = SIGKILL;
        u->send_sigkill = true;
        u->send_sighup = false;
        u->same_pgrp = false;
        u->timeout_start_usec = 90 * USEC_PER_SEC;
        u->timeout_stop_usec = 90 * USEC_PER_SEC;
        u->restart_usec = 100 * USEC_PER_MSEC;
        u->restart_steps = 0;
        u->restart_max_delay_usec = u->runtime_max_usec = u->job_timeout_usec = USEC_INFINITY;
        u->watchdog_usec = 0;
        u->watchdog_signal = SIGABRT;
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
        u->accept = false;
        u->fixed_random_delay = false;
        u->max_connections = 64;
        u->max_connections_per_source = 0;
        u->trigger_burst = UINT_MAX;
        u->trigger_interval = 2 * USEC_PER_SEC;
        u->socket_mode = 0666;
        u->backlog = SOMAXCONN;
        u->remove_on_stop = false;
        u->pass_credentials = false;
        u->symlinks = strv_free(u->symlinks);
        u->socket_service = mfree(u->socket_service);
        u->activated_service = NULL;
        /* Keep the live endpoints and their accept queues until the next stop. */
        if (u->type == UNIT_SOCKET && !u->bound_before_reload &&
            (u->active_state == UNIT_ACTIVE || (u->listen && u->listen->fd >= 0)))
                u->bound_before_reload = TAKE_PTR(u->listen);
        u->listen = socket_listen_free(u->listen);
        u->timers = timer_spec_free(u->timers);
        u->timer_unit = mfree(u->timer_unit);
        u->timer_stamp_path = mfree(u->timer_stamp_path);
        u->paths = path_spec_free(u->paths);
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

int unit_set_bad_setting(Unit *u, const char *message) {
        int r;

        u->load_state = UNIT_BAD_SETTING;
        r = free_and_strdup(&u->load_error, message);
        return r < 0 ? r : -ENOEXEC;
}

int unit_validate_settings(Unit *u) {
        int r;

        STRV_FOREACH(name, u->sockets) {
                r = unit_add_dependency(u, DEP_WANTS, *name);
                if (r < 0)
                        return r;
                r = unit_add_dependency(u, DEP_AFTER, *name);
                if (r < 0)
                        return r;
        }
        if (u->type == UNIT_SLICE) {
                _cleanup_free_ char *parent = NULL;

                r = slice_build_parent_slice(u->name, &parent);
                if (r < 0)
                        return unit_set_bad_setting(u, "Invalid slice name");
                free_and_replace(u->slice, parent);
        } else if (IN_SET(u->type, UNIT_SERVICE, UNIT_SOCKET) && !u->slice) {
                u->slice = strdup(u->manager->user_mode ? "-.slice" : "system.slice");
                if (!u->slice)
                        return -ENOMEM;
        }
        if (u->slice) {
                r = unit_add_dependency(u, DEP_REQUIRES, u->slice);
                if (r < 0)
                        return r;
                r = unit_add_dependency(u, DEP_AFTER, u->slice);
                if (r < 0)
                        return r;
        }
        if (u->type == UNIT_SERVICE && u->service_kind != SERVICE_ONESHOT &&
            u->commands[PHASE_START] && u->commands[PHASE_START]->next)
                return unit_set_bad_setting(u, "Only oneshot services may specify multiple ExecStart commands");
        if (u->service_kind == SERVICE_ONESHOT && IN_SET(u->restart_policy, RESTART_ALWAYS, RESTART_ON_SUCCESS))
                return unit_set_bad_setting(u, "Invalid restart policy for oneshot");
        if (u->type == UNIT_SERVICE && !u->commands[PHASE_START])
                return unit_set_bad_setting(u, "Service has no ExecStart= setting");
        if (u->type == UNIT_SERVICE && (u->service_kind == SERVICE_NOTIFY || u->watchdog_usec > 0) &&
            u->notify_access == NOTIFY_NONE)
                u->notify_access = NOTIFY_MAIN;
        if (u->type == UNIT_SERVICE && u->service_kind == SERVICE_DBUS && !u->bus_name)
                return unit_set_bad_setting(u, "Service has no BusName= setting");
        if (u->trigger_burst == UINT_MAX)
                u->trigger_burst = u->accept ? 150 : 15;
        if (u->type == UNIT_SOCKET && !u->listen)
                return unit_set_bad_setting(u, "Socket has no Listen= setting");
        if (u->type == UNIT_SOCKET && !strv_isempty(u->symlinks)) {
                unsigned nodes = 0;
                for (SocketListen *s = u->listen; s; s = s->next)
                        if (path_is_absolute(s->address))
                                nodes++;
                if (nodes != 1)
                        return unit_set_bad_setting(u, "Symlinks= requires exactly one filesystem listener");
        }
        if (u->type == UNIT_SOCKET && !u->socket_service) {
                _cleanup_free_ char *service = NULL;
                if (u->accept) {
                        _cleanup_free_ char *prefix = NULL;
                        r = unit_name_to_prefix(u->name, &prefix);
                        if (r < 0)
                                return r;
                        service = strjoin(prefix, "@.service");
                        if (!service)
                                return -ENOMEM;
                } else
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
        if (u->type == UNIT_TIMER && !u->timers)
                return unit_set_bad_setting(u, "Timer has no On*= setting");
        if (u->type == UNIT_TIMER && !u->timer_unit) {
                _cleanup_free_ char *service = NULL;
                r = unit_name_change_suffix(u->name, ".service", &service);
                if (r < 0)
                        return r;
                u->timer_unit = TAKE_PTR(service);
        }
        if (u->type == UNIT_PATH && !u->paths)
                return unit_set_bad_setting(u, "Path has no Path*= setting");
        if (u->type == UNIT_PATH && !u->path_unit) {
                _cleanup_free_ char *service = NULL;
                r = unit_name_change_suffix(u->name, ".service", &service);
                if (r < 0)
                        return r;
                u->path_unit = TAKE_PTR(service);
        }
        u->load_state = UNIT_LOADED;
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

char** unit_dependencies(Unit *u, DependencyKind kind) {
        char **ret = NULL;

        for (Dependency *d = u->dependencies; d; d = d->next)
                if (d->kind == kind && strv_extend(&ret, d->name) < 0)
                        return strv_free(ret);
        return ret;
}

const char* service_kind_to_string(ServiceKind kind) {
        static const char *const names[] = {
                [SERVICE_SIMPLE] = "simple",
                [SERVICE_EXEC] = "exec",
                [SERVICE_FORKING] = "forking",
                [SERVICE_NOTIFY] = "notify",
                [SERVICE_ONESHOT] = "oneshot",
                [SERVICE_DBUS] = "dbus",
        };
        return kind >= 0 && (size_t) kind < ELEMENTSOF(names) ? names[kind] : "simple";
}

const char* restart_policy_to_string(RestartPolicy policy) {
        static const char *const names[] = {
                [RESTART_NO] = "no",
                [RESTART_ON_SUCCESS] = "on-success",
                [RESTART_ON_FAILURE] = "on-failure",
                [RESTART_ON_ABNORMAL] = "on-abnormal",
                [RESTART_ON_WATCHDOG] = "on-watchdog",
                [RESTART_ON_ABORT] = "on-abort",
                [RESTART_ALWAYS] = "always",
        };
        return policy >= 0 && (size_t) policy < ELEMENTSOF(names) ? names[policy] : "no";
}

/* kill_mode_table/kill_whom_table in the pinned src/core/kill.c. */
const char* kill_mode_to_string(KillMode mode) {
        static const char *const names[] = {
                [KILL_CONTROL_GROUP] = "control-group",
                [KILL_PROCESS] = "process",
                [KILL_MIXED] = "mixed",
                [KILL_NONE] = "none",
        };
        return mode >= 0 && mode < (KillMode) ELEMENTSOF(names) ? names[mode] : "control-group";
}

KillMode kill_mode_from_string(const char *s) {
        static const struct {
                const char *name;
                KillMode mode;
        } table[] = {
                { "control-group", KILL_CONTROL_GROUP }, { "process", KILL_PROCESS },
                { "mixed", KILL_MIXED }, { "none", KILL_NONE },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq_ptr(s, table[i].name))
                        return table[i].mode;
        return _KILL_MODE_INVALID;
}

KillWhom kill_whom_from_string(const char *s) {
        static const struct {
                const char *name;
                KillWhom whom;
        } table[] = {
                { "main", KILL_MAIN }, { "control", KILL_CONTROL }, { "all", KILL_ALL },
                { "main-fail", KILL_MAIN_FAIL }, { "control-fail", KILL_CONTROL_FAIL },
                { "all-fail", KILL_ALL_FAIL },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq_ptr(s, table[i].name))
                        return table[i].whom;
        return _KILL_WHOM_INVALID;
}

static int specifier_unit_part(
                char specifier,
                const void *data _unused_,
                const char *root _unused_,
                const void *userdata,
                char **ret) {

        const Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *part = NULL;
        int r;

        if (specifier == 'N')
                return unit_name_to_prefix_and_instance(u->name, ret);
        if (IN_SET(specifier, 'i', 'I', 'f')) {
                r = unit_name_to_instance(u->name, &part);
                if (r < 0)
                        return r;
                if (specifier == 'f')
                        return part ? unit_name_path_unescape(part, ret) : unit_name_to_path(u->name, ret);
                if (specifier == 'I')
                        return unit_name_unescape(strempty(part), ret);
                return strdup_to(ret, strempty(part));
        }

        r = unit_name_to_prefix(u->name, &part);
        if (r < 0)
                return r;
        const char *dash = IN_SET(specifier, 'j', 'J') ? strrchr(part, '-') : NULL;
        const char *value = dash ? dash + 1 : part;
        if (IN_SET(specifier, 'P', 'J'))
                return unit_name_unescape(value, ret);
        return strdup_to(ret, value);
}

/* The manager's identity is independent of User=/Group=. Avoid NSS even for user managers. */
static int specifier_identity(
                char specifier,
                const void *data _unused_,
                const char *root _unused_,
                const void *userdata,
                char **ret) {

        const Unit *u = ASSERT_PTR(userdata);
        uid_t uid = u->manager->user_mode ? getuid() : 0;
        gid_t gid = u->manager->user_mode ? getgid() : 0;
        _cleanup_free_ struct passwd *pw = NULL;
        _cleanup_free_ struct group *gr = NULL;
        int r;

        if (specifier == 'U')
                return asprintf(ret, UID_FMT, uid) < 0 ? -ENOMEM : 0;
        if (specifier == 'G')
                return asprintf(ret, GID_FMT, gid) < 0 ? -ENOMEM : 0;
        if (specifier == 'g') {
                if (gid == 0)
                        return strdup_to(ret, "root");
                char id[DECIMAL_STR_MAX(gid_t)];
                xsprintf(id, GID_FMT, gid);
                return strdup_to(ret, lite_getgrnam(id, &gr) < 0 ? id : gr->gr_name);
        }
        if (specifier == 'u' && uid == 0)
                return strdup_to(ret, "root");
        r = lite_getpwuid(uid, &pw);
        if (r < 0) {
                if (specifier == 'u')
                        return asprintf(ret, UID_FMT, uid) < 0 ? -ENOMEM : 0;
                if (uid == 0)
                        return strdup_to(ret, specifier == 'h' ? "/root" : "/bin/sh");
                return r;
        }
        return strdup_to(ret, specifier == 'h' ? pw->pw_dir : specifier == 's' ? pw->pw_shell : pw->pw_name);
}

static int specifier_directory(
                char specifier,
                const void *data,
                const char *root _unused_,
                const void *userdata,
                char **ret) {

        const Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *home = NULL;
        const char *variable, *suffix;
        int r;

        if (!u->manager->user_mode)
                return strdup_to(ret, data);

        switch (specifier) {
        case 'C':
                variable = "XDG_CACHE_HOME";
                suffix = ".cache";
                break;
        case 'D':
                variable = "XDG_DATA_HOME";
                suffix = ".local/share";
                break;
        case 'E':
                variable = "XDG_CONFIG_HOME";
                suffix = ".config";
                break;
        default:
                variable = "XDG_STATE_HOME";
                suffix = ".local/state";
        }

        const char *base = secure_getenv(variable);
        if (isempty(base) || !path_is_absolute(base)) {
                r = specifier_identity('h', NULL, NULL, u, &home);
                if (r < 0)
                        return r;
                base = home;
        }
        *ret = path_join(base, home ? suffix : NULL, specifier == 'L' ? "log" : NULL);
        return *ret ? 0 : -ENOMEM;
}

static int unit_printf_internal(Unit *u, const char *format, size_t max_length, bool name_only, char **ret) {
        const Specifier table[] = {
                { 'I', specifier_unit_part, NULL },
                { 'P', specifier_unit_part, NULL },
                { 'J', specifier_unit_part, NULL },
                { 'f', specifier_unit_part, NULL },
                { 'y', specifier_real_path, u->fragment_path },
                { 'Y', specifier_real_directory, u->fragment_path },
                { 'h', specifier_identity, NULL },
                { 's', specifier_identity, NULL },
                { 'C', specifier_directory, "/var/cache" },
                { 'D', specifier_directory, "/usr/share" },
                { 'E', specifier_directory, "/etc" },
                { 'L', specifier_directory, "/var/log" },
                { 'S', specifier_directory, "/var/lib" },
                { 't', specifier_string, u->manager->runtime_root },
                COMMON_TMP_SPECIFIERS,

                /* Only the following specifiers are valid in unit references. */
                { 'n', specifier_string, u->name },
                { 'N', specifier_unit_part, NULL },
                { 'i', specifier_unit_part, NULL },
                { 'p', specifier_unit_part, NULL },
                { 'j', specifier_unit_part, NULL },
                { 'u', specifier_identity, NULL },
                { 'U', specifier_identity, NULL },
                { 'g', specifier_identity, NULL },
                { 'G', specifier_identity, NULL },
                COMMON_SYSTEM_SPECIFIERS,
                {}
        };
        const Specifier *start = table;
        if (name_only)
                while (start->specifier != 'n')
                        start++;
        return specifier_printf(format, max_length, start, NULL, u, ret);
}

int unit_name_printf(Unit *u, const char *format, char **ret) {
        return unit_printf_internal(u, format, UNIT_NAME_MAX-1, true, ret);
}

int unit_specifier_printf(Unit *u, const char *format, size_t max_length, char **ret) {
        return unit_printf_internal(u, format, max_length, false, ret);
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
                        if (unit_name_is_valid(de->d_name, UNIT_NAME_ANY) && install_instance_matches(u, de->d_name) &&
                            is_symlink(path) > 0 &&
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
        else if (u->type == UNIT_SLICE && u->load_state == UNIT_LOADED && !u->fragment_path)
                state = "static";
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

UnitFileChange* unit_file_changes_free(UnitFileChange *changes, size_t n) {
        if (!changes)
                return NULL;

        for (size_t i = 0; i < n; i++) {
                free(changes[i].type);
                free(changes[i].path);
                free(changes[i].source);
        }
        return mfree(changes);
}

static int unit_file_change_add(
                UnitFileChange **changes,
                size_t *n,
                const char *type,
                const char *path,
                const char *source) {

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

static int install_link(
                const char *source,
                const char *path,
                bool force,
                UnitFileChange **changes,
                size_t *n) {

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
        _cleanup_free_ char *old = NULL;
        r = readlink_malloc(path, &old);
        if (r < 0)
                return r;
        r = symlink_atomic(source, path);
        if (r < 0)
                return r;
        r = unit_file_change_add(changes, n, "unlink", path, NULL);
        if (r < 0)
                return r;
        (*changes)[*n - 1].source = TAKE_PTR(old);
        return unit_file_change_add(changes, n, "symlink", path, source);
}

char* manager_unit_config_path(Manager *m, bool runtime) {
        if (runtime)
                return path_join(m->runtime_root, m->user_mode ? "systemd/user" : "systemd/system");
        return strdup(m->unit_paths[0]);
}

static int enable_one_unit(
                Manager *m,
                Unit *u,
                const char *config,
                bool force,
                Set **visited,
                bool *install_info,
                UnitFileChange **changes,
                size_t *n) {

        _cleanup_free_ char *source = NULL;
        int r;

        /* Implicit slices have loadable state but no file to install. */
        if (!u->fragment_path)
                return -ENOENT;

        if (unit_name_is_valid(u->name, UNIT_NAME_TEMPLATE) && u->default_instance) {
                _cleanup_free_ char *instance = NULL;

                r = unit_name_replace_instance(u->name, u->default_instance, &instance);
                if (r < 0)
                        return r;
                /* An absolute template need not be searchable yet. Publish
                 * its link in the same rollback transaction as the instance. */
                _cleanup_free_ char *dir = NULL;
                r = path_extract_directory(u->fragment_path, &dir);
                if (r < 0)
                        return r;
                if (!strv_contains(m->unit_paths, dir)) {
                        _cleanup_free_ char *link = path_join(config, u->name);
                        if (!link)
                                return -ENOMEM;
                        r = install_link(u->fragment_path, link, force, changes, n);
                        if (r < 0)
                                return r;
                }
                Unit *other = manager_load_unit(m, instance);
                return other ? enable_one_unit(m, other, config, force, visited, install_info, changes, n) : -EINVAL;
        }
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
                if (path_startswith(source, *dir) && filename_is_valid(path_startswith(source, *dir))) {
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
                        r = install_link(source, path, force, changes, n);
                        if (r < 0)
                                return r;
                }
        }

        STRV_FOREACH(also, u->also) {
                _cleanup_free_ char *expanded = NULL;

                r = unit_specifier_printf(u, *also, UNIT_NAME_MAX, &expanded);
                if (r < 0)
                        return r;
                Unit *other = manager_load_unit(m, expanded);
                if (!other)
                        return -EINVAL;
                r = enable_one_unit(m, other, config, force, visited, install_info, changes, n);
                if (r < 0)
                        return r;
        }
        return 0;
}

static int remove_install_link(const char *path, UnitFileChange **changes, size_t *n) {
        _cleanup_free_ char *old = NULL;
        int r = readlink_malloc(path, &old);
        if (r < 0)
                return r;
        r = unit_file_change_add(changes, n, "unlink", path, old);
        if (r < 0)
                return r;
        return unlink(path) < 0 ? -errno : 0;
}

static void rollback_install_links(UnitFileChange *changes, size_t n) {
        for (size_t i = n; i > 0; i--) {
                UnitFileChange *c = changes + i - 1;
                if (streq(c->type, "symlink") && link_points_to_unit(c->path, c->source)) {
                        if (unlink(c->path) < 0 && errno != ENOENT)
                                log_warning_errno(errno, "Failed to remove %s during rollback: %m", c->path);
                } else if (streq(c->type, "unlink") && c->source && symlink(c->source, c->path) < 0)
                        log_warning_errno(errno, "Failed to restore %s during rollback: %m", c->path);
        }
}

static int disable_one_unit(
                Manager *m, Unit *u, const char *config, Set **visited, bool *install_info,
                UnitFileChange **changes, size_t *n);

static int preset_files(Manager *m, char ***ret) {
        _cleanup_strv_free_ char **dirs = NULL;

        STRV_FOREACH(path, m->unit_paths)
                if (strv_extendf(&dirs, "%s-preset", *path) < 0)
                        return -ENOMEM;
        return conf_files_list_strv(ret, ".preset", NULL, 0, (const char *const*) dirs);
}

/* The first matching preset wins. Only named units are processed. */
static int preset_action(char **presets, const char *name, char ***instances) {
        STRV_FOREACH(path, presets) {
                _cleanup_fclose_ FILE *f = fopen(*path, "re");
                if (!f)
                        return -errno;
                for (;;) {
                        _cleanup_free_ char *line = NULL;
                        int r = read_line(f, LONG_LINE_MAX, &line);
                        if (r < 0)
                                return r;
                        if (r == 0)
                                break;
                        char *rest = line, *action = strtok_r(rest, WHITESPACE, &rest);
                        char *pattern = strtok_r(NULL, WHITESPACE, &rest);
                        if (!action || !pattern || fnmatch(pattern, name, FNM_NOESCAPE) != 0)
                                continue;
                        if (streq(action, "enable")) {
                                if (streq(pattern, name) && unit_name_is_valid(name, UNIT_NAME_TEMPLATE))
                                        for (char *id; (id = strtok_r(NULL, WHITESPACE, &rest)); ) {
                                                _cleanup_free_ char *instance = NULL;

                                                if (IN_SET(*id, '#', ';'))
                                                        break;
                                                r = unit_name_replace_instance(name, id, &instance);
                                                if (r < 0)
                                                        return r;
                                                r = strv_consume(instances, TAKE_PTR(instance));
                                                if (r < 0)
                                                        return r;
                                        }
                                return 1;
                        }
                        if (streq(action, "disable"))
                                return 0;
                        if (streq(action, "ignore"))
                                return 2;
                }
        }
        return 1;
}

static int revert_properties(Manager *m, const char *name, UnitFileChange **changes, size_t *n) {
        bool runtime;
        FOREACH_ARGUMENT(runtime, false, true) {
                _cleanup_free_ char *config = manager_unit_config_path(m, runtime);
                _cleanup_free_ char *dir = config ? strjoin(config, "/", name, ".d") : NULL;
                _cleanup_free_ char *path = dir ? path_join(dir, SL_PROPERTIES_FILE) : NULL;
                if (!path)
                        return -ENOMEM;
                _cleanup_close_ int fd = open(dir, O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
                if (fd < 0) {
                        if (errno == ENOENT)
                                continue;
                        return -errno;
                }
                _cleanup_close_ int saved = openat(fd, SL_PROPERTIES_FILE, O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
                if (saved < 0) {
                        if (errno == ENOENT)
                                continue;
                        return -errno;
                }
                char header[STRLEN(SL_PROPERTIES_HEADER)];
                if (read(saved, header, sizeof header) != sizeof header ||
                    memcmp(header, SL_PROPERTIES_HEADER, sizeof header) != 0)
                        continue;
                if (unlinkat(fd, SL_PROPERTIES_FILE, 0) < 0) {
                        if (errno == ENOENT)
                                continue;
                        return -errno;
                }
                int r = unit_file_change_add(changes, n, "unlink", path, NULL);
                if (r < 0)
                        return r;
                (void) rmdir(dir);
        }
        return 0;
}

int manager_install_unit_files(
                Manager *m,
                const char *method,
                char **files,
                bool runtime,
                bool force,
                bool *ret_install_info,
                UnitFileChange **ret_changes,
                size_t *ret_n) {

        _cleanup_free_ char *config = NULL;
        _cleanup_set_free_ Set *visited = NULL;
        UnitFileChange *changes = NULL;
        size_t n = 0;
        bool install_info = false;
        int r;

        _cleanup_strv_free_ char **presets = NULL;
        bool preset = startswith(method, "PresetUnitFiles");
        if (preset) {
                r = preset_files(m, &presets);
                if (r < 0)
                        return r;
        }
        if (streq(method, "ReenableUnitFiles")) {
                r = manager_disable_unit_files(m, files, runtime, NULL, &changes, &n);
                if (r < 0)
                        return r;
        }
        config = manager_unit_config_path(m, runtime);
        if (!config) {
                r = -ENOMEM;
                goto fail;
        }
        STRV_FOREACH(file, files) {
                if (streq(method, "RevertUnitFiles")) {
                        if (!unit_name_is_valid(*file, UNIT_NAME_ANY)) {
                                r = -EINVAL;
                                goto fail;
                        }
                        r = revert_properties(m, *file, &changes, &n);
                        if (r < 0)
                                goto fail;
                        continue;
                }
                if (streq(method, "LinkUnitFiles")) {
                        _cleanup_free_ char *name = NULL, *path = NULL;
                        struct stat st;

                        if (!path_is_absolute(*file) || path_extract_filename(*file, &name) < 0 ||
                            !unit_name_is_valid(name, UNIT_NAME_ANY) || stat(*file, &st) < 0 || !S_ISREG(st.st_mode)) {
                                r = -EINVAL;
                                goto fail;
                        }
                        path = path_join(config, name);
                        if (!path) {
                                r = -ENOMEM;
                                goto fail;
                        }
                        if (!path_equal(*file, path)) {
                                r = install_link(*file, path, force, &changes, &n);
                                if (r < 0)
                                        goto fail;
                        }
                        continue;
                }
                if (preset) {
                        if (!unit_name_is_valid(*file, UNIT_NAME_ANY)) {
                                r = -EINVAL;
                                goto fail;
                        }
                        _cleanup_strv_free_ char **instances = NULL;
                        r = preset_action(presets, *file, &instances);
                        if (r < 0)
                                goto fail;
                        if (r == 2 || (r == 0 && streq(method, "PresetUnitFilesEnable")) ||
                            (r == 1 && streq(method, "PresetUnitFilesDisable")))
                                continue;
                        if (!strv_isempty(instances)) {
                                STRV_FOREACH(instance, instances) {
                                        Unit *target = manager_load_unit(m, *instance);
                                        r = target ? enable_one_unit(m, target, config, force, &visited,
                                                                     &install_info, &changes, &n) : -EINVAL;
                                        if (r < 0)
                                                goto fail;
                                }
                                continue;
                        }
                        if (r == 0) {
                                Unit *target = manager_load_unit(m, *file);
                                r = target ? disable_one_unit(m, target, config, &visited, &install_info, &changes, &n) : -EINVAL;
                                if (r < 0)
                                        goto fail;
                                continue;
                        }
                }
                if (STR_IN_SET(method, "MaskUnitFiles", "UnmaskUnitFiles", "SetDefaultTarget")) {
                        bool set_default = streq(method, "SetDefaultTarget");
                        _cleanup_free_ char *path = NULL;
                        const char *source = "/dev/null";

                        if (!unit_name_is_valid(*file, UNIT_NAME_ANY)) {
                                r = -EINVAL;
                                goto fail;
                        }
                        if (set_default) {
                                Unit *target = manager_load_unit(m, *file);
                                if (!target || target->type != UNIT_TARGET || streq(*file, "default.target") ||
                                    target->load_state != UNIT_LOADED || !target->fragment_path) {
                                        r = -EINVAL;
                                        goto fail;
                                }
                                source = target->fragment_path;
                        }
                        path = path_join(config, set_default ? "default.target" : *file);
                        if (!path) {
                                r = -ENOMEM;
                                goto fail;
                        }
                        if (streq(method, "UnmaskUnitFiles")) {
                                if (!link_points_to_unit(path, "/dev/null"))
                                        continue;
                                r = remove_install_link(path, &changes, &n);
                        } else
                                r = install_link(source, path, force, &changes, &n);
                        if (r < 0)
                                goto fail;
                        continue;
                }
                _cleanup_free_ char *base = NULL;
                Unit *u;
                if (path_is_absolute(*file)) {
                        r = path_extract_filename(*file, &base);
                        if (r < 0)
                                goto fail;
                        if (!unit_name_is_valid(base, UNIT_NAME_ANY)) {
                                r = -EINVAL;
                                goto fail;
                        }
                        /* Install metadata must not shadow a live unit of the same name. */
                        u = unit_alloc(m, base);
                        if (!u) {
                                r = -ENOMEM;
                                goto fail;
                        }
                        r = unit_load_path(u, *file);
                        if (r >= 0)
                                r = enable_one_unit(m, u, config, force, &visited, &install_info, &changes, &n);
                        unit_free(u);
                        if (r < 0)
                                goto fail;
                        continue;
                } else {
                        u = manager_load_unit(m, *file);
                        if (!u) {
                                r = -EINVAL;
                                goto fail;
                        }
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
        rollback_install_links(changes, n);
        unit_file_changes_free(changes, n);
        return r;
}

/* Only remove links in the selected installation layer. Other search paths
 * supply fragments and vendor defaults, even if they are writable. */
static int remove_install_links(
                Unit *u,
                const char *dir,
                bool dependency_dir,
                UnitFileChange **changes,
                size_t *n) {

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
                r = remove_install_link(path, changes, n);
                if (r < 0)
                        return r;
        }
        return 0;
}

static int disable_one_unit(
                Manager *m,
                Unit *u,
                const char *config,
                Set **visited,
                bool *install_info,
                UnitFileChange **changes,
                size_t *n) {

        int r = set_put_strdup(visited, u->name);
        if (r <= 0)
                return r;

        *install_info |= unit_has_install_info(u);
        STRV_FOREACH(name, u->also) {
                _cleanup_free_ char *expanded = NULL;

                r = unit_specifier_printf(u, *name, UNIT_NAME_MAX, &expanded);
                if (r < 0)
                        return r;
                Unit *other = manager_load_unit(m, expanded);
                if (!other)
                        return -EINVAL;
                r = disable_one_unit(m, other, config, visited, install_info, changes, n);
                if (r < 0)
                        return r;
        }
        return remove_install_links(u, config, false, changes, n);
}

int manager_disable_unit_files(
                Manager *m,
                char **files,
                bool runtime,
                bool *ret_install_info,
                UnitFileChange **ret_changes,
                size_t *ret_n) {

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
        rollback_install_links(changes, n);
        unit_file_changes_free(changes, n);
        return r;
}
