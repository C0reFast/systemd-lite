/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "alloc-util.h"
#include "bus-internal.h"
#include "dirent-util.h"
#include "fd-util.h"
#include "format-util.h"
#include "log.h"
#include "manager.h"
#include "mkdir.h"
#include "path-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"

static void print_show(Unit *u, char **properties) {
        static const char *const all[] = {
                "Id", "Description", "LoadState", "ActiveState", "SubState",
                "FragmentPath", "UnitFileState", "MainPID", "ExecMainPID",
                "Result", "Environment", "WorkingDirectory", "Type",
                "Restart", "TimeoutStartUSec", "TimeoutStopUSec",
                "RemainAfterExit", "StatusText", "NRestarts",
                "Requires", "Wants", "After", "Before", "Conflicts",
        };

        for (size_t i = 0; i < ELEMENTSOF(all); i++) {
                const char *p = all[i];
                if (!strv_isempty(properties) && !strv_contains(properties, p))
                        continue;

                if (streq(p, "Id"))
                        printf("Id=%s\n", u->name);
                else if (streq(p, "Description"))
                        printf("Description=%s\n", u->description ?: u->name);
                else if (streq(p, "LoadState"))
                        printf("LoadState=%s\n", unit_load_state_to_string(u->load_state));
                else if (streq(p, "ActiveState"))
                        printf("ActiveState=%s\n", unit_active_state_to_string(u->active_state));
                else if (streq(p, "SubState"))
                        printf("SubState=%s\n", u->substate ?: "dead");
                else if (streq(p, "FragmentPath"))
                        printf("FragmentPath=%s\n", u->fragment_path ?: "");
                else if (streq(p, "UnitFileState")) {
                        _cleanup_free_ char *state = NULL;
                        (void) unit_file_state(u, &state);
                        printf("UnitFileState=%s\n", state ?: "");
                } else if (STR_IN_SET(p, "MainPID", "ExecMainPID"))
                        printf("%s=" PID_FMT "\n", p, streq(p, "MainPID") ? u->main_pid : u->exec_main_pid);
                else if (streq(p, "Result"))
                        printf("Result=%s\n", u->result ?: "success");
                else if (streq(p, "Environment")) {
                        printf("Environment=");
                        STRV_FOREACH(e, u->environment)
                                printf("%s%s", e == u->environment ? "" : " ", *e);
                        printf("\n");
                } else if (streq(p, "WorkingDirectory"))
                        printf("WorkingDirectory=%s\n", u->working_directory ?: "");
                else if (streq(p, "Type"))
                        printf("Type=%s\n", service_kind_to_string(u->service_kind));
                else if (streq(p, "Restart"))
                        printf("Restart=%s\n", restart_policy_to_string(u->restart_policy));
                else if (streq(p, "TimeoutStartUSec"))
                        printf("TimeoutStartUSec=%" PRIu64 "\n", u->timeout_start_usec);
                else if (streq(p, "TimeoutStopUSec"))
                        printf("TimeoutStopUSec=%" PRIu64 "\n", u->timeout_stop_usec);
                else if (streq(p, "RemainAfterExit"))
                        printf("RemainAfterExit=%s\n", yes_no(u->remain_after_exit));
                else if (streq(p, "StatusText"))
                        printf("StatusText=%s\n", u->status_text ?: "");
                else if (streq(p, "NRestarts"))
                        printf("NRestarts=%u\n", u->n_restarts);
                else if (STR_IN_SET(p, "Requires", "Wants", "After", "Before", "Conflicts")) {
                        DependencyKind k = streq(p, "Requires") ? DEP_REQUIRES :
                                           streq(p, "Wants") ? DEP_WANTS :
                                           streq(p, "After") ? DEP_AFTER :
                                           streq(p, "Before") ? DEP_BEFORE : DEP_CONFLICTS;
                        _cleanup_strv_free_ char **deps = unit_dependencies(u, k);
                        printf("%s=", p);
                        STRV_FOREACH(d, deps)
                                printf("%s%s", d == deps ? "" : " ", *d);
                        printf("\n");
                }
        }
}

static int cli_show(Manager *m, char **units, char **properties) {
        STRV_FOREACH(name, units) {
                Unit *u = manager_load_unit(m, *name);
                if (!u) {
                        log_error("Invalid unit name %s.", *name);
                        return -EINVAL;
                }
                print_show(u, properties);
        }
        return 0;
}

static int cli_list_units(Manager *m) {
        printf("%-40s %-10s %-12s %-12s %s\n", "UNIT", "LOAD", "ACTIVE", "SUB", "DESCRIPTION");
        for (Unit *u = m->units; u; u = u->next)
                printf("%-40s %-10s %-12s %-12s %s\n",
                       u->name,
                       unit_load_state_to_string(u->load_state),
                       unit_active_state_to_string(u->active_state),
                       u->substate ?: "dead",
                       u->description ?: "");
        return 0;
}

static int cli_list_unit_files(Manager *m) {
        _cleanup_strv_free_ char **seen = NULL;

        printf("%-40s %s\n", "UNIT FILE", "STATE");
        STRV_FOREACH(dir, m->unit_paths) {
                _cleanup_closedir_ DIR *d = opendir(*dir);

                if (!d)
                        continue;
                FOREACH_DIRENT(de, d, break) {
                        _cleanup_free_ char *state = NULL;
                        Unit *u;

                        if (!unit_name_is_valid(de->d_name, UNIT_NAME_ANY) || strv_contains(seen, de->d_name))
                                continue;
                        if (strv_extend(&seen, de->d_name) < 0)
                                return -ENOMEM;
                        u = manager_load_unit(m, de->d_name);
                        if (u)
                                (void) unit_file_state(u, &state);
                        printf("%-40s %s\n", de->d_name, state ?: "unknown");
                }
        }
        return 0;
}

/* Direct peers receive JobRemoved on the same connection as the method
 * reply, including jobs completed before the caller begins waiting. */
static int cli_wait_job(sd_bus *bus, const char *job) {
        for (;;) {
                _cleanup_(sd_bus_message_unrefp) sd_bus_message *message = NULL;
                const char *path, *result;
                int r = sd_bus_process(bus, &message);
                if (r < 0)
                        return r;
                if (r == 0) {
                        r = sd_bus_wait(bus, UINT64_MAX);
                        if (r < 0)
                                return r;
                        continue;
                }
                if (!message || !sd_bus_message_is_signal(message, "org.freedesktop.systemd1.Manager", "JobRemoved"))
                        continue;
                r = sd_bus_message_read(message, "uoss", NULL, &path, NULL, &result);
                if (r < 0)
                        return r;
                if (streq(path, job))
                        return streq(result, "done") ? 0 : -EIO;
        }
}

static int cli_control(Manager *m, const char *verb, char **units) {
        static const char *const methods[][2] = {
                { "start", "StartUnit" }, { "stop", "StopUnit" }, { "restart", "RestartUnit" },
                { "try-restart", "TryRestartUnit" }, { "reload", "ReloadUnit" }, { "daemon-reload", "Reload" },
        };
        const char *method = NULL;
        for (size_t i = 0; i < ELEMENTSOF(methods); i++)
                if (streq(verb, methods[i][0]))
                        method = methods[i][1];
        if (!method)
                return -EINVAL;

        _cleanup_(sd_bus_close_unrefp) sd_bus *bus = NULL;
        _cleanup_(sd_bus_error_free) sd_bus_error error = SD_BUS_ERROR_NULL;
        _cleanup_free_ char *escaped = bus_address_escape(m->runtime_root);
        _cleanup_free_ char *addr = escaped ? strjoin("unix:path=", escaped, "/systemd/private") : NULL;
        if (!addr)
                return -ENOMEM;
        int r = sd_bus_new(&bus);
        if (r < 0)
                return r;
        r = sd_bus_set_address(bus, addr);
        if (r < 0)
                return r;
        r = sd_bus_start(bus);
        if (r < 0)
                return r;
        const char *dest = "org.freedesktop.systemd1", *path = "/org/freedesktop/systemd1",
                   *iface = "org.freedesktop.systemd1.Manager";
        if (streq(method, "Reload"))
                return sd_bus_call_method(bus, dest, path, iface, method, &error, NULL, NULL);
        if (strv_isempty(units))
                return -EINVAL;
        STRV_FOREACH(name, units) {
                _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
                const char *job;
                r = sd_bus_call_method(bus, dest, path, iface, method, &error, &reply, "ss", *name, "replace");
                if (r < 0)
                        return log_error_errno(r, "%s %s: %s", verb, *name, error.message ?: strerror(-r));
                r = sd_bus_message_read(reply, "o", &job);
                if (r < 0)
                        return r;
                r = cli_wait_job(bus, job);
                if (r < 0)
                        return r;
        }
        return 0;
}

static int run_cli(Manager *m, const char *verb, char **units, char **properties, bool daemon) {
        int r;

        if ((m->user_mode || !daemon) && !STR_IN_SET(verb, "show", "status", "list-units", "list-unit-files")) {
                r = cli_control(m, verb, units);
                return r < 0 ? log_error_errno(r, "Manager %s failed: %m", verb) : 0;
        }

        /* A separate CLI process only reads persisted state; it must not
         * waitpid() the live daemon's children. Only the daemon drives jobs. */
        (void) manager_restore_state(m);

        if (streq(verb, "show"))
                return cli_show(m, units, properties);
        if (streq(verb, "status")) {
                STRV_FOREACH(name, units) {
                        Unit *u = manager_load_unit(m, *name);
                        if (!u)
                                return -EINVAL;
                        printf("* %s - %s\n", u->name, u->description ?: u->name);
                        printf("     Loaded: %s (%s)\n", unit_load_state_to_string(u->load_state),
                               u->fragment_path ?: "not-found");
                        printf("     Active: %s (%s)\n", unit_active_state_to_string(u->active_state),
                               u->substate ?: "dead");
                        if (u->main_pid > 0)
                                printf("   Main PID: " PID_FMT "\n", u->main_pid);
                }
                return 0;
        }
        if (streq(verb, "list-units"))
                return cli_list_units(m);
        if (streq(verb, "list-unit-files"))
                return cli_list_unit_files(m);
        if (streq(verb, "daemon-reload"))
                return manager_reload(m);

        if (STR_IN_SET(verb, "start", "stop", "restart", "reload", "try-restart")) {
                if (strv_isempty(units)) {
                        log_error("No unit specified.");
                        return -EINVAL;
                }
                STRV_FOREACH(name, units) {
                        Unit *u = manager_load_unit(m, *name);
                        if (!u) {
                                log_error("Invalid unit name %s.", *name);
                                return -EINVAL;
                        }
                        if (u->load_state == UNIT_NOT_FOUND) {
                                log_error("Unit %s not found.", *name);
                                return -ENOENT;
                        }
                        if ((u->refuse_manual_start && STR_IN_SET(verb, "start", "restart", "try-restart")) ||
                            (u->refuse_manual_stop && STR_IN_SET(verb, "stop", "restart", "try-restart")))
                                return -EPERM;
                        if (streq(verb, "start"))
                                r = manager_start_unit(m, u, true);
                        else if (streq(verb, "stop"))
                                r = manager_stop_unit(m, u, true);
                        else if (streq(verb, "restart"))
                                r = manager_restart_unit(m, u, true);
                        else if (streq(verb, "reload"))
                                r = manager_reload_unit(m, u, true);
                        else if (u->active_state == UNIT_ACTIVE)
                                r = manager_restart_unit(m, u, true);
                        else
                                r = 0;
                        if (r < 0) {
                                log_error_errno(r, "Failed to %s %s: %m", verb, *name);
                                return r;
                        }
                }
                return 0;
        }

        log_error("Unknown command '%s'.", verb);
        return -EINVAL;
}

int main(int argc, char *argv[]) {
        _cleanup_(manager_freep) Manager *m = NULL;
        _cleanup_strv_free_ char **unit_paths = NULL, **properties = NULL, **units = NULL;
        bool user_mode = false, test_mode = false, strict_environment = false;
        const char *verb = NULL;
        int r, c;

        enum {
                ARG_STRICT_ENVIRONMENT = 0x100,
        };

        static const struct option options[] = {
                { "strict-environment", no_argument, NULL, ARG_STRICT_ENVIRONMENT },
                { "user",      no_argument,       NULL, 'u' },
                { "test-mode", no_argument,       NULL, 't' },
                { "unit-path", required_argument, NULL, 'P' },
                { "property",  required_argument, NULL, 'p' },
                { "version",   no_argument,       NULL, 'V' },
                { "help",      no_argument,       NULL, 'h' },
                {}
        };

        log_set_max_level(LOG_INFO);
        log_parse_environment();

        while ((c = getopt_long(argc, argv, "p:h", options, NULL)) >= 0)
                switch (c) {
                case ARG_STRICT_ENVIRONMENT:
                        strict_environment = true;
                        break;
                case 'u':
                        user_mode = true;
                        break;
                case 't':
                        test_mode = true;
                        break;
                case 'P':
                        if (strv_extend(&unit_paths, optarg) < 0)
                                return log_oom();
                        break;
                case 'p':
                        if (strv_extend(&properties, optarg) < 0)
                                return log_oom();
                        break;
                case 'V':
                        puts("systemd-lite " SYSTEMD_LITE_VERSION);
                        return 0;
                case 'h':
                        printf("Usage: systemd-lite [--user] [--strict-environment] [--test-mode] [--unit-path=DIR] "
                               "COMMAND [UNIT...] [-p PROPERTY...]\n");
                        return 0;
                default:
                        return -EINVAL;
                }

        if (optind < argc)
                verb = argv[optind++];
        for (int i = optind; i < argc; i++)
                if (strv_extend(&units, argv[i]) < 0)
                        return log_oom();

        /* Mirror systemctl: an unprivileged client talks to the user scope.
         * A container image with USER set starts the manager as that user,
         * so plain `systemd-lite` (PID 1) and bare CLI verbs must behave
         * like their --user forms. Explicit test/embedded configurations
         * (--test-mode, --unit-path, SYSTEMD_LITE_RUNTIME) keep system mode
         * so the black-box suites can run unprivileged. */
        if (!user_mode && geteuid() != 0 && !test_mode &&
            strv_isempty(unit_paths) && !secure_getenv("SYSTEMD_LITE_RUNTIME"))
                user_mode = true;

        /* Containers have no logind to provision $XDG_RUNTIME_DIR. Default
         * it to the documented /run/user/<uid> location for both daemon and
         * clients so they agree without any session setup. When that path
         * cannot be created (plain USER image: /run or /run/user is root-
         * owned), fall back to a directory under the user's home; the same
         * rule runs in every client, so they still agree. */
        if (user_mode && !secure_getenv("XDG_RUNTIME_DIR")) {
                _cleanup_free_ char *runtime = NULL;
                bool usable = false;
                if (asprintf(&runtime, "/run/user/" UID_FMT, geteuid()) < 0)
                        return log_oom();
                struct stat st;
                if (stat(runtime, &st) >= 0)
                        usable = S_ISDIR(st.st_mode) && st.st_uid == geteuid();
                else if (errno == ENOENT) {
                        /* Probe with the real mkdir chain: access(W_OK) lies
                         * for root-owned dirs on some overlay setups. */
                        r = mkdir_parents(runtime, 0755);
                        if (r >= 0 || r == -EEXIST)
                                usable = mkdir(runtime, 0700) >= 0 || errno == EEXIST;
                }
                if (!usable) {
                        const char *home = secure_getenv("HOME");
                        if (!home || home[0] != '/')
                                return log_error_errno(SYNTHETIC_ERRNO(ENOTDIR),
                                                       "Cannot derive XDG_RUNTIME_DIR: /run/user/" UID_FMT " is not usable and $HOME is not set; set XDG_RUNTIME_DIR explicitly.",
                                                       geteuid());
                        free(runtime);
                        runtime = path_join(home, ".local/state/systemd-lite/runtime");
                        if (!runtime)
                                return log_oom();
                }
                if (setenv("XDG_RUNTIME_DIR", runtime, 0) < 0)
                        return log_error_errno(errno, "Failed to set XDG_RUNTIME_DIR: %m");
        }

        r = manager_new(user_mode, test_mode, unit_paths, &m);
        if (r < 0)
                return log_error_errno(r, "Failed to allocate manager: %m");

        m->strict_environment = strict_environment && !user_mode;

        if (!verb) {
                if (getpid() == 1 || test_mode || user_mode) {
                        r = manager_run_daemon(m);
                        return r < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
                }
                log_error("No command specified. Use --help for usage.");
                return -EINVAL;
        }

        r = run_cli(m, verb, units, properties, /* daemon= */ getpid() == 1 || test_mode || user_mode);
        return r < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
