/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alloc-util.h"
#include "manager.h"
#include "fd-util.h"
#include "path-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-def.h"
#include "unit-name.h"

static void command_free(Command *c) {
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

static void socket_listen_free(SocketListen *s) {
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
        free(u->substate);
        free(u->description);
        free(u->fragment_path);
        strv_free(u->dropin_paths);
        strv_free(u->documentation);
        strv_free(u->aliases);
        free(u->load_error);
        free(u->result);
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
        for (CommandPhase p = 0; p < _PHASE_MAX; p++)
                command_free(u->commands[p]);
        sd_event_source_disable_unref(u->child_source);
        sd_event_source_disable_unref(u->timeout_source);
        sd_event_source_disable_unref(u->exec_source);
        sd_event_source_disable_unref(u->poll_source);
        sd_event_source_disable_unref(u->timer_source_real);
        sd_event_source_disable_unref(u->timer_source_monotonic);
        sd_event_source_disable_unref(u->path_source);
        safe_close(u->path_inotify_fd);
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
                .timeout_start_usec = 90 * USEC_PER_SEC,
                .timeout_stop_usec = 90 * USEC_PER_SEC,
                .restart_usec = 100 * USEC_PER_MSEC,
                .restart_interval_usec = 10 * USEC_PER_SEC,
                .restart_burst = 5,
                .exec_fd = -EBADF,
                .path_inotify_fd = -EBADF,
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
        /* Listen specs are re-parsed; close any previously opened fds. */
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

int unit_file_state(Unit *u, char **ret) {
        const char *state;
        bool has_install = false;

        if (u->load_state == UNIT_MASKED)
                state = "masked";
        else if (u->load_state == UNIT_NOT_FOUND || !u->fragment_path)
                state = "not-found";
        else if (u->type == UNIT_TARGET || u->aliases)
                state = "static";
        else {
                /* A unit with an [Install] section is disabled until enabled. */
                FILE *f = fopen(u->fragment_path, "re");
                if (f) {
                        char line[4096];
                        while (fgets(line, sizeof line, f))
                                if (streq(strstrip(line), "[Install]")) {
                                        has_install = true;
                                        break;
                                }
                        fclose(f);
                }
                state = has_install ? "disabled" : "static";
        }
        return free_and_strdup(ret, state);
}
