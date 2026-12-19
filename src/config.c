/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "alloc-util.h"
#include "conf-parser.h"
#include "dropin.h"
#include "env-util.h"
#include "escape.h"
#include "exit-status.h"
#include "extract-word.h"
#include "log.h"
#include "manager.h"
#include "parse-util.h"
#include "path-util.h"
#include "set.h"
#include "signal-util.h"
#include "specifier.h"
#include "stat-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "user-util.h"

static const char unit_sections[] = "Unit\0Service\0Target\0Slice\0Socket\0Timer\0Path\0Install\0-X-Unit\0-X-Service\0";

#define UNIT_OFFSET(field) ((void*) offsetof(Unit, field))

/* Like config_item_table_lookup(), but table data holds offsets into Unit. */
static int unit_item_table_lookup(
                const void *table,
                const char *section,
                const char *lvalue,
                ConfigParserCallback *ret_func,
                int *ret_ltype,
                void **ret_data,
                void *userdata) {

        for (const ConfigTableItem *t = table; t->lvalue; t++) {
                if (!streq(lvalue, t->lvalue) || !streq_ptr(section, t->section))
                        continue;
                *ret_func = t->parse;
                *ret_ltype = t->ltype;
                *ret_data = t->data ? (uint8_t*) userdata + (uintptr_t) t->data : NULL;
                return 1;
        }
        *ret_func = NULL;
        *ret_ltype = 0;
        *ret_data = NULL;
        return 0;
}

typedef enum StringSetting {
        STRING_FULL,
        STRING_NAME,
        STRING_PATH,
        STRING_IDENTITY,
        STRING_JOB_MODE,
} StringSetting;

static int parse_string(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype,
                const char *rvalue,
                void *data,
                void *userdata) {

        char **s = ASSERT_PTR(data);
        _cleanup_free_ char *copy = NULL;

        if (isempty(rvalue)) {
                *s = mfree(*s);
                return 0;
        }
        /* Installation reads the template to find DefaultInstance=. Resolve and
         * validate identities when the instantiated unit is loaded. */
        if (ltype == STRING_IDENTITY && unit_name_is_valid(unit, UNIT_NAME_TEMPLATE))
                return free_and_strdup(s, rvalue);
        if (streq(lvalue, "DefaultInstance") && !unit_name_is_valid(unit, UNIT_NAME_TEMPLATE))
                return 0;
        if (ltype == STRING_JOB_MODE) {
                if (!STR_IN_SET(rvalue, "fail", "replace", "replace-irreversibly", "ignore-dependencies", "ignore-requirements")) {
                        log_syntax(unit, LOG_WARNING, filename, line, 0, "Ignoring unsupported %s=%s", lvalue, rvalue);
                        return 0;
                }
                return free_and_strdup(s, rvalue);
        }

        int r = ltype == STRING_NAME ? unit_name_printf(userdata, rvalue, &copy) :
                unit_specifier_printf(userdata, rvalue, ltype == STRING_PATH ? PATH_MAX-1 : SIZE_MAX, &copy);
        if (r == -ENOMEM)
                return r;
        if (ltype == STRING_IDENTITY &&
            (r < 0 || !valid_user_group_name(copy, VALID_USER_ALLOW_NUMERIC|VALID_USER_RELAX))) {
                log_syntax(unit, LOG_ERR, filename, line, r, "Invalid identity in %s=%s", lvalue, rvalue);
                return -ENOEXEC;
        }
        if (r < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid %s= specifier, ignoring: %s", lvalue, rvalue);
                return 0;
        }
        if (streq(lvalue, "DefaultInstance")) {
                if (isempty(copy)) {
                        *s = mfree(*s);
                        return 0;
                }
                if (!unit_instance_is_valid(copy)) {
                        log_syntax(unit, LOG_WARNING, filename, line, 0, "Ignoring invalid DefaultInstance=%s", copy);
                        return 0;
                }
        }
        if (streq(lvalue, "Slice") && !slice_name_is_valid(copy)) {
                log_syntax(unit, LOG_WARNING, filename, line, 0, "Ignoring invalid Slice=%s", copy);
                return 0;
        }
        free_and_replace(*s, copy);
        return 0;
}

static int parse_boolean_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata _unused_) {

        int r;

        if (!data) /* accepted but not modelled */
                return 0;
        if (streq(lvalue, "RuntimeDirectoryPreserve") && streq(rvalue, "restart")) {
                ((Unit*) userdata)->preserve_on_restart = true;
                *(bool*) data = false;
                return 0;
        }
        r = parse_boolean(rvalue);
        if (r < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid boolean for %s, ignoring: %s", lvalue, rvalue);
                return 0;
        }
        if (streq(lvalue, "RuntimeDirectoryPreserve"))
                ((Unit*) userdata)->preserve_on_restart = false;
        *(bool*) data = r;
        return 0;
}

static int parse_usec_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        usec_t value;
        int r;

        r = parse_sec(rvalue, &value);
        if (r < 0)
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid time for %s, ignoring: %s", lvalue, rvalue);
        else if (streq(lvalue, "TimeoutSec"))
                u->timeout_start_usec = u->timeout_stop_usec = value;
        else
                *(usec_t*) ASSERT_PTR(data) = value;
        return 0;
}

static int parse_unsigned_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata _unused_) {

        unsigned *v = ASSERT_PTR(data);
        int r;

        r = safe_atou(rvalue, v);
        if (r < 0)
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid number for %s, ignoring: %s", lvalue, rvalue);
        return 0;
}

static int parse_execution_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        if (streq(lvalue, "Nice")) {
                if (isempty(rvalue)) {
                        u->nice_level = INT_MAX;
                        return 0;
                }
                r = parse_nice(rvalue, &u->nice_level);
        } else {
                struct rlimit limit;

                if (isempty(rvalue)) {
                        u->limits[ltype] = mfree(u->limits[ltype]);
                        return 0;
                }
                r = rlimit_parse(ltype, rvalue, &limit);
                if (r >= 0) {
                        if (!u->limits[ltype]) {
                                u->limits[ltype] = new(struct rlimit, 1);
                                if (!u->limits[ltype])
                                        return -ENOMEM;
                        }
                        *u->limits[ltype] = limit;
                }
        }
        if (r == -ENOMEM)
                return r;
        if (r < 0)
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid %s=, ignoring: %s", lvalue, rvalue);
        return 0;
}

static int parse_mode_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata _unused_) {

        mode_t *mode = ASSERT_PTR(data);
        unsigned m;
        int r;

        if (streq(lvalue, "UMask") && isempty(rvalue)) {
                *mode = ((Unit*) userdata)->manager->default_umask;
                return 0;
        }
        r = parse_mode(rvalue, &m);
        if (r >= 0 && streq(lvalue, "UMask") && m > 0777)
                r = -EINVAL;
        if (r < 0)
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid mode for %s, ignoring: %s", lvalue, rvalue);
        else
                *mode = m;
        return 0;
}

static int parse_dependencies(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);

        if (isempty(rvalue)) {
                Dependency **p = &u->dependencies;
                while (*p) {
                        if ((*p)->kind == (DependencyKind) ltype) {
                                Dependency *dead = *p;
                                *p = dead->next;
                                free(dead->name);
                                free(dead);
                        } else
                                p = &(*p)->next;
                }
                return 0;
        }

        for (const char *p = rvalue;;) {
                _cleanup_free_ char *word = NULL;
                int r;

                r = extract_first_word(&p, &word, NULL, EXTRACT_RETAIN_ESCAPE);
                if (r == 0)
                        break;
                if (r < 0) {
                        log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid dependency list, ignoring: %s", rvalue);
                        break;
                }
                _cleanup_free_ char *expanded = NULL;

                r = unit_name_printf(u, word, &expanded);
                if (r >= 0)
                        r = unit_add_dependency(u, ltype, expanded);
                if (r < 0)
                        log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid dependency %s, ignoring.", word);
        }
        return 0;
}

static int parse_environment_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        char ***env = ASSERT_PTR(data);

        if (isempty(rvalue)) {
                *env = strv_free(*env);
                return 0;
        }
        for (const char *p = rvalue;;) {
                _cleanup_free_ char *word = NULL;
                _cleanup_free_ char *expanded = NULL;
                int r;

                r = extract_first_word(&p, &word, NULL, EXTRACT_CUNESCAPE|EXTRACT_UNQUOTE);
                if (r == 0)
                        break;
                if (r < 0) {
                        log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid environment list, ignoring: %s", rvalue);
                        break;
                }
                /* systemd.exec(5): specifier expansion is performed on
                 * Environment= assignments; $VAR stays literal. */
                r = unit_specifier_printf(u, word, SIZE_MAX, &expanded);
                if (r < 0) {
                        log_syntax(unit, LOG_WARNING, filename, line, r,
                                   "Failed to resolve specifiers, ignoring: %s", word);
                        continue;
                }
                if (!env_assignment_is_valid(expanded)) {
                        log_syntax(unit, LOG_WARNING, filename, line, 0, "Invalid environment assignment, ignoring: %s", word);
                        continue;
                }
                if (strv_env_replace_consume(env, TAKE_PTR(expanded)) < 0)
                        return -ENOMEM;
        }
        return 0;
}

static int parse_strv_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata) {

        char ***list = ASSERT_PTR(data);
        _cleanup_strv_free_ char **items = NULL;
        int r;

        if (isempty(rvalue)) {
                *list = strv_free(*list);
                return 0;
        }
        if (((Unit*) userdata)->manager->user_mode &&
            STR_IN_SET(lvalue, "StateDirectory", "CacheDirectory", "LogsDirectory")) {
                log_syntax(unit, LOG_WARNING, filename, line, 0, "Ignoring %s= in user mode.", lvalue);
                return 0;
        }
        bool search = streq(lvalue, "ExecSearchPath");
        bool absolute = search || streq(lvalue, "Symlinks");
        bool path = absolute || streq(lvalue, "EnvironmentFile") || endswith(lvalue, "Directory");
        r = strv_split_full(&items, rvalue, search ? ":" : NULL, EXTRACT_UNQUOTE|EXTRACT_CUNESCAPE);
        if (r < 0)
                return r == -ENOMEM ? r : 0;

        STRV_FOREACH(item, items) {
                _cleanup_free_ char *expanded = NULL;

                r = unit_specifier_printf(userdata, *item, path ? PATH_MAX-1 : SIZE_MAX, &expanded);
                if (r == -ENOMEM)
                        return r;
                if (r < 0 || (absolute && (!path_is_absolute(expanded) || !path_is_normalized(expanded))) ||
                    (streq(lvalue, "PassEnvironment") && !env_name_is_valid(expanded)) ||
                    (streq(lvalue, "UnsetEnvironment") && !env_name_is_valid(expanded) && !env_assignment_is_valid(expanded))) {
                        log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid %s= entry, ignoring: %s", lvalue, *item);
                        continue;
                }
                if (search && strv_contains(*list, expanded))
                        continue;
                r = strv_consume(list, TAKE_PTR(expanded));
                if (r < 0)
                        return r;
        }
        return 0;
}

static int parse_install_strv(
                const char *unit _unused_,
                const char *filename _unused_,
                unsigned line _unused_,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata _unused_) {

        char ***list = ASSERT_PTR(data);
        _cleanup_strv_free_ char **items = NULL;
        int r;

        if (isempty(rvalue)) {
                *list = strv_free(*list);
                return 0;
        }
        r = strv_split_full(&items, rvalue, NULL, EXTRACT_UNQUOTE|EXTRACT_CUNESCAPE);
        if (r < 0)
                return 0;
        return strv_extend_strv(list, items, false);
}

static int parse_service_sockets(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **items = NULL;
        int r;

        if (isempty(rvalue)) {
                u->sockets = strv_free(u->sockets);
                u->sockets_set = false;
                return 0;
        }
        r = strv_split_full(&items, rvalue, NULL, EXTRACT_UNQUOTE|EXTRACT_CUNESCAPE);
        if (r < 0)
                return 0;
        STRV_FOREACH(item, items) {
                _cleanup_free_ char *name = NULL;
                r = unit_name_printf(u, *item, &name);
                if (r < 0 || !endswith(name, ".socket")) {
                        log_syntax(unit, LOG_WARNING, filename, line, r,
                                   "Invalid Sockets= unit, ignoring: %s", *item);
                        continue;
                }
                r = strv_extend(&u->sockets, name);
                if (r < 0)
                        return r;
        }
        u->sockets_set = true;
        return 0;
}

static int parse_command(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        Command **list = &u->commands[ltype];
        const char *p = rvalue;
        bool more;

        if (isempty(rvalue)) {
                while (*list) {
                        Command *dead = *list;
                        *list = dead->next;
                        free(dead->path);
                        strv_free(dead->argv);
                        free(dead);
                }
                return 0;
        }

        do {
                _cleanup_free_ char *first = NULL;
                _cleanup_strv_free_ char **argv = NULL;
                Command *command;
                const char *f;
                bool ignore = false, no_expand = false, separate_argv0 = false;
                int r;

                more = false;
                r = extract_first_word(&p, &first, NULL, EXTRACT_UNQUOTE|EXTRACT_CUNESCAPE);
                if (r <= 0)
                        return 0;
                if (streq(first, ";")) {
                        more = true;
                        continue;
                }

                f = first;
                for (;;) {
                        if (*f == '-' && !ignore)
                                ignore = true;
                        else if (*f == ':' && !no_expand)
                                no_expand = true;
                        else if (*f == '@' && !separate_argv0)
                                separate_argv0 = true;
                        else if (IN_SET(*f, '+', '!'))
                                ; /* Credential/sandbox prefixes are non-goals in this manager. */
                        else
                                break;
                        f++;
                }
                if (isempty(f) || (!path_is_absolute(f) && !filename_is_valid(f))) {
                        log_syntax(unit, LOG_ERR, filename, line, 0, "Invalid executable path: %s", f);
                        return -ENOEXEC;
                }
                if (!separate_argv0 && strv_extend(&argv, f) < 0)
                        return -ENOMEM;

                while (!isempty(p)) {
                        _cleanup_free_ char *word = NULL;

                        if (p[0] == ';' && (!p[1] || strchr(WHITESPACE, p[1]))) {
                                p++;
                                p = skip_leading_chars(p, NULL);
                                more = true;
                                break;
                        }
                        if (p[0] == '\\' && p[1] == ';' && (!p[2] || strchr(WHITESPACE, p[2]))) {
                                p += 2;
                                p = skip_leading_chars(p, NULL);
                                if (strv_extend(&argv, ";") < 0)
                                        return -ENOMEM;
                                continue;
                        }
                        r = extract_first_word(&p, &word, NULL, EXTRACT_UNQUOTE|EXTRACT_CUNESCAPE);
                        if (r <= 0)
                                break;
                        if (strv_consume(&argv, TAKE_PTR(word)) < 0)
                                return -ENOMEM;
                }
                if (strv_isempty(argv)) {
                        log_syntax(unit, LOG_ERR, filename, line, 0, "Command has no arguments: %s", rvalue);
                        return -ENOEXEC;
                }

                command = new0(Command, 1);
                if (!command)
                        return -ENOMEM;
                *command = (Command) {
                        .path = strdup(f),
                        .argv = TAKE_PTR(argv),
                        .ignore_failure = ignore,
                        .no_env_expand = no_expand,
                };
                if (!command->path) {
                        strv_free(command->argv);
                        free(command);
                        return -ENOMEM;
                }
                /* Append: execution order must match file order. */
                Command **tail = list;
                while (*tail)
                        tail = &(*tail)->next;
                *tail = command;
        } while (more);

        return 0;
}

static int parse_service_kind(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);

        u->notify_reload = streq(rvalue, "notify-reload");
        if (streq(rvalue, "simple"))
                u->service_kind = SERVICE_SIMPLE;
        else if (streq(rvalue, "exec"))
                u->service_kind = SERVICE_EXEC;
        else if (streq(rvalue, "forking"))
                u->service_kind = SERVICE_FORKING;
        else if (streq(rvalue, "notify") || streq(rvalue, "notify-reload"))
                u->service_kind = SERVICE_NOTIFY;
        else if (streq(rvalue, "oneshot"))
                u->service_kind = SERVICE_ONESHOT;
        else if (streq(rvalue, "dbus"))
                u->service_kind = SERVICE_DBUS;
        else {
                log_syntax(unit, LOG_WARNING, filename, line, 0,
                           "Unsupported service type '%s'; using simple.", rvalue);
                u->service_kind = SERVICE_SIMPLE;
        }
        return 0;
}

/* config_parse_kill_mode()/config_parse_signal() in the pinned
 * src/core/load-fragment.c: invalid values warn and keep the default. */
static int parse_kill_mode(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        KillMode mode = kill_mode_from_string(rvalue);
        if (mode < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, 0, "Invalid KillMode= value, ignoring: %s", rvalue);
                return 0;
        }
        u->kill_mode = mode;
        return 0;
}

static int parse_exit_filter(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata _unused_) {

        ExitFilter *filter = ASSERT_PTR(data);

        if (isempty(rvalue))
                *filter = (ExitFilter) {};
        for (;;) {
                _cleanup_free_ char *word = NULL;
                int r = extract_first_word(&rvalue, &word, NULL, EXTRACT_UNQUOTE);
                if (r <= 0)
                        return r == -ENOMEM ? r : 0;

                int status = exit_status_from_string(word);
                if (status >= 0)
                        filter->status[status] = true;
                else {
                        int sig = signal_from_string(word);
                        if (sig > 0 && sig < NSIG)
                                filter->signal[sig] = true;
                        else
                                log_syntax(unit, LOG_WARNING, filename, line, 0,
                                           "Ignoring invalid %s= value '%s'.", lvalue, word);
                }
        }
}

static int parse_signal_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata _unused_) {

        int *sig = ASSERT_PTR(data);
        int r = signal_from_string(rvalue);
        if (r <= 0) {
                log_syntax(unit, LOG_WARNING, filename, line, r, "Failed to parse signal name, ignoring: %s", rvalue);
                return 0;
        }
        *sig = r;
        return 0;
}

static int parse_restart_policy(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        static const struct {
                const char *name;
                RestartPolicy policy;
        } table[] = {
                { "no", RESTART_NO },
                { "on-success", RESTART_ON_SUCCESS },
                { "on-failure", RESTART_ON_FAILURE },
                { "on-abnormal", RESTART_ON_ABNORMAL },
                { "on-watchdog", RESTART_ON_WATCHDOG },
                { "on-abort", RESTART_ON_ABORT },
                { "always", RESTART_ALWAYS },
        };

        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq(rvalue, table[i].name)) {
                        u->restart_policy = table[i].policy;
                        return 0;
                }
        log_syntax(unit, LOG_WARNING, filename, line, 0, "Invalid Restart= value, ignoring: %s", rvalue);
        return 0;
}

static int parse_working_directory(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        bool missing_ok = false;
        int r;

        if (isempty(rvalue)) {
                u->working_directory = mfree(u->working_directory);
                u->working_directory_missing_ok = false;
                return 0;
        }
        if (rvalue[0] == '-') {
                missing_ok = true;
                rvalue++;
        }
        _cleanup_free_ char *expanded = NULL;
        r = unit_specifier_printf(u, rvalue, PATH_MAX, &expanded);
        if (r < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, r,
                           "Failed to resolve specifiers in WorkingDirectory=, ignoring: %s", rvalue);
                return 0;
        }
        /* Validate after specifier expansion: %h and friends expand to
         * absolute paths but do not start with '/'. */
        if (!path_is_absolute(expanded) && !streq(expanded, "~")) {
                log_syntax(unit, LOG_WARNING, filename, line, 0, "WorkingDirectory= must be absolute, ignoring: %s", rvalue);
                return 0;
        }
        if (free_and_strdup(&u->working_directory, expanded) < 0)
                return -ENOMEM;
        u->working_directory_missing_ok = missing_ok;
        return 0;
}

static int parse_socket_listen(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *address = NULL;
        SocketListen *s;
        int r;

        if (isempty(rvalue)) {
                u->listen = socket_listen_free(u->listen);
                return 0;
        }
        r = unit_specifier_printf(u, rvalue, PATH_MAX, &address);
        if (r < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, r,
                           "Failed to resolve specifiers in %s, ignoring: %s", lvalue, rvalue);
                return 0;
        }
        s = new0(SocketListen, 1);
        if (!s)
                return -ENOMEM;
        *s = (SocketListen) {
                .kind = strdup(startswith(lvalue, "Listen") ?: lvalue),
                .address = TAKE_PTR(address),
                .fd = -EBADF,
        };
        if (!s->kind || !s->address) {
                free(s->kind);
                free(s->address);
                free(s);
                return -ENOMEM;
        }
        /* Keep configuration order: LISTEN_FDS order follows file order. */
        SocketListen **tail = &u->listen;
        while (*tail)
                tail = &(*tail)->next;
        *tail = s;
        return 0;
}

static int parse_notify_access(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue _unused_,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        NotifyAccess a;

        a = notify_access_from_string(rvalue);
        if (a < 0)
                log_syntax(unit, LOG_WARNING, filename, line, 0,
                           "Invalid NotifyAccess= value, ignoring: %s", rvalue);
        else
                u->notify_access = a;
        return 0;
}

static int parse_timer_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        TimerSpec *t;
        usec_t usec = 0;
        int r;

        if (isempty(rvalue)) {
                u->timers = timer_spec_free(u->timers);
                return 0;
        }
        _cleanup_free_ char *expanded = NULL;
        r = unit_specifier_printf(u, rvalue, SIZE_MAX, &expanded);
        if (r < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid %s= specifier, ignoring: %s", lvalue, rvalue);
                return r == -ENOMEM ? r : 0;
        }
        rvalue = expanded;
        if (!streq(lvalue, "OnCalendar") && parse_sec(rvalue, &usec) < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, 0, "Invalid timer value, ignoring: %s", rvalue);
                return 0;
        }
        t = new0(TimerSpec, 1);
        if (!t)
                return -ENOMEM;
        *t = (TimerSpec) {
                .kind = strdup(lvalue),
                .value = strdup(rvalue),
                .usec = usec,
        };
        if (!t->kind || !t->value) {
                free(t->kind);
                free(t->value);
                free(t);
                return -ENOMEM;
        }
        if (streq(lvalue, "OnCalendar")) {
                r = calendar_spec_from_string(rvalue, &t->calendar);
                if (r < 0) {
                        log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid calendar spec, ignoring: %s", rvalue);
                        free(t->kind);
                        free(t->value);
                        free(t);
                        return 0;
                }
        }
        t->next = u->timers;
        u->timers = t;
        return 0;
}

static int parse_path_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *path = NULL;
        PathSpec *p;
        int r;

        if (isempty(rvalue)) {
                u->paths = path_spec_free(u->paths);
                return 0;
        }
        r = unit_specifier_printf(u, rvalue, PATH_MAX, &path);
        if (r == -ENOMEM)
                return r;
        if (r < 0 || !path_is_absolute(path)) {
                log_syntax(unit, LOG_WARNING, filename, line, r, "Invalid path for %s, ignoring: %s", lvalue, rvalue);
                return 0;
        }
        p = new0(PathSpec, 1);
        if (!p)
                return -ENOMEM;
        *p = (PathSpec) { .kind = strdup(lvalue), .path = TAKE_PTR(path) };
        if (!p->kind) {
                free(p->path);
                free(p);
                return -ENOMEM;
        }
        p->next = u->paths;
        u->paths = p;
        return 0;
}

/* systemd.unit(5) conditions: "!" negates, "|" marks a trigger condition.
 * Reset conditions and assertions independently. */
static int parse_condition(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data _unused_,
                void *userdata) {

        Unit *u = ASSERT_PTR(userdata);
        UnitCondition **list = &u->conditions;
        _cleanup_free_ char *argument = NULL;
        bool trigger = false, negate = false;
        int r;

        if (isempty(rvalue)) {
                while (*list) {
                        if (!!startswith((*list)->kind, "Assert") != !!startswith(lvalue, "Assert")) {
                                list = &(*list)->next;
                                continue;
                        }
                        UnitCondition *dead = *list;
                        *list = dead->next;
                        free(dead->kind);
                        free(dead->argument);
                        free(dead);
                }
                return 0;
        }
        for (;;) {
                if (*rvalue == '|')
                        trigger = true;
                else if (*rvalue == '!')
                        negate = true;
                else
                        break;
                rvalue++;
        }
        r = unit_specifier_printf(u, rvalue, PATH_MAX, &argument);
        if (r < 0) {
                log_syntax(unit, LOG_WARNING, filename, line, r,
                           "Failed to resolve specifiers in %s, ignoring: %s", lvalue, rvalue);
                return 0;
        }
        UnitCondition *c = new0(UnitCondition, 1);
        if (!c)
                return -ENOMEM;
        *c = (UnitCondition) {
                .kind = strdup(lvalue),
                .argument = TAKE_PTR(argument),
                .trigger = trigger,
                .negate = negate,
        };
        if (!c->kind) {
                free(c->argument);
                free(c);
                return -ENOMEM;
        }
        /* Append: evaluation order must match file order. */
        UnitCondition **tail = list;
        while (*tail)
                tail = &(*tail)->next;
        *tail = c;
        return 0;
}

static int parse_stdio(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section _unused_,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue,
                void *data,
                void *userdata) {

        char **setting = ASSERT_PTR(data);
        bool input = streq(lvalue, "StandardInput");

        if (isempty(rvalue) || streq(rvalue, "inherit")) {
                *setting = mfree(*setting);
                return 0;
        }
        if (STR_IN_SET(rvalue, "null", "socket"))
                return free_and_strdup(setting, rvalue);
        if (!input && (startswith(rvalue, "file:") || startswith(rvalue, "append:") ||
                       startswith(rvalue, "truncate:"))) {
                _cleanup_free_ char *expanded = NULL;
                if (unit_specifier_printf(userdata, rvalue, PATH_MAX, &expanded) >= 0 &&
                    path_is_absolute(strchr(expanded, ':') + 1)) {
                        free_and_replace(*setting, expanded);
                        return 0;
                }
        }
        log_syntax(unit, LOG_WARNING, filename, line, 0, "Unsupported %s= value '%s', ignoring.", lvalue, rvalue);
        return 0;
}

static int ignore_setting(
                const char *unit,
                const char *filename,
                unsigned line,
                const char *section,
                unsigned section_line _unused_,
                const char *lvalue,
                int ltype _unused_,
                const char *rvalue _unused_,
                void *data _unused_,
                void *userdata _unused_) {

        static Set *warned = NULL;
        _cleanup_free_ char *key = NULL;
        int r;

        key = strjoin(section, ".", lvalue);
        if (!key)
                return -ENOMEM;
        if (set_contains(warned, key))
                return 0;
        r = set_put_strdup(&warned, key);
        if (r < 0)
                return r;
        log_syntax(unit, LOG_WARNING, filename, line, 0,
                   "Setting [%s] %s is outside systemd-lite's scope; ignoring.", section, lvalue);
        return 0;
}

static const ConfigTableItem config_items[] = {
        { "Unit", "Description", parse_string, STRING_FULL, UNIT_OFFSET(description) },
        { "Unit", "Documentation", parse_strv_setting, 0, UNIT_OFFSET(documentation) },
        { "Unit", "Requires", parse_dependencies, DEP_REQUIRES, 0 },
        { "Unit", "Wants", parse_dependencies, DEP_WANTS, 0 },
        { "Unit", "Conflicts", parse_dependencies, DEP_CONFLICTS, 0 },
        { "Unit", "Before", parse_dependencies, DEP_BEFORE, 0 },
        { "Unit", "After", parse_dependencies, DEP_AFTER, 0 },
        { "Unit", "PartOf", parse_dependencies, DEP_PART_OF, 0 },
        { "Unit", "BindsTo", parse_dependencies, DEP_BINDS_TO, 0 },
        { "Unit", "RequiresOverridable", parse_dependencies, DEP_REQUIRES, 0 },
        { "Unit", "Requisite", parse_dependencies, DEP_REQUISITE, 0 },
        { "Unit", "StopWhenUnneeded", parse_boolean_setting, 0, UNIT_OFFSET(stop_when_unneeded) },
        { "Unit", "RefuseManualStart", parse_boolean_setting, 0, UNIT_OFFSET(refuse_manual_start) },
        { "Unit", "RefuseManualStop", parse_boolean_setting, 0, UNIT_OFFSET(refuse_manual_stop) },
        { "Unit", "DefaultDependencies", parse_boolean_setting, 0, UNIT_OFFSET(default_dependencies) },
        { "Unit", "StartLimitBurst", parse_unsigned_setting, 0, UNIT_OFFSET(restart_burst) },
        { "Unit", "StartLimitIntervalSec", parse_usec_setting, 0, UNIT_OFFSET(restart_interval_usec) },
        { "Unit", "ConditionPathExists", parse_condition, 0, 0 },
        { "Unit", "ConditionDirectoryNotEmpty", parse_condition, 0, 0 },
        { "Unit", "ConditionPathIsDirectory", parse_condition, 0, 0 },
        { "Unit", "ConditionPathIsSymbolicLink", parse_condition, 0, 0 },
        { "Unit", "ConditionFileNotEmpty", parse_condition, 0, 0 },
        { "Unit", "ConditionFileIsExecutable", parse_condition, 0, 0 },
        { "Unit", "ConditionPathExistsGlob", parse_condition, 0, 0 },
        { "Unit", "AssertPathExists", parse_condition, 0, 0 },
        { "Unit", "AssertDirectoryNotEmpty", parse_condition, 0, 0 },
        { "Unit", "AssertPathIsDirectory", parse_condition, 0, 0 },
        { "Unit", "AssertPathIsSymbolicLink", parse_condition, 0, 0 },
        { "Unit", "AssertFileNotEmpty", parse_condition, 0, 0 },
        { "Unit", "AssertFileIsExecutable", parse_condition, 0, 0 },
        { "Unit", "AssertPathExistsGlob", parse_condition, 0, 0 },
        { "Unit", "OnFailure", parse_dependencies, DEP_ON_FAILURE, 0 },
        { "Unit", "OnSuccess", parse_dependencies, DEP_ON_SUCCESS, 0 },
        { "Unit", "OnFailureJobMode", parse_string, STRING_JOB_MODE, UNIT_OFFSET(failure_mode) },
        { "Unit", "OnSuccessJobMode", parse_string, STRING_JOB_MODE, UNIT_OFFSET(success_mode) },
        { "Unit", "PropagatesReloadTo", ignore_setting, 0, 0 },
        { "Unit", "ReloadPropagatedFrom", ignore_setting, 0, 0 },
        { "Unit", "JoinsNamespaceOf", ignore_setting, 0, 0 },
        { "Unit", "AllowIsolate", parse_boolean_setting, 0, UNIT_OFFSET(allow_isolate) },
        { "Unit", "IgnoreOnIsolate", parse_boolean_setting, 0, UNIT_OFFSET(ignore_on_isolate) },
        { "Unit", "JobTimeoutSec", parse_usec_setting, 0, UNIT_OFFSET(job_timeout_usec) },
        { "Unit", "JobRunningTimeoutSec", ignore_setting, 0, 0 },
        { "Unit", "FailureAction", ignore_setting, 0, 0 },
        { "Unit", "SuccessAction", ignore_setting, 0, 0 },
        { "Unit", "StartLimitAction", ignore_setting, 0, 0 },
        { "Unit", "CollectMode", ignore_setting, 0, 0 },
        { "Unit", "SourcePath", ignore_setting, 0, 0 },

        { "Service", "Type", parse_service_kind, 0, 0 },
        { "Service", "ExecCondition", parse_command, PHASE_CONDITION, 0 },
        { "Service", "ExecStartPre", parse_command, PHASE_START_PRE, 0 },
        { "Service", "ExecStart", parse_command, PHASE_START, 0 },
        { "Service", "ExecStartPost", parse_command, PHASE_START_POST, 0 },
        { "Service", "ExecReload", parse_command, PHASE_RELOAD, 0 },
        { "Service", "ExecStop", parse_command, PHASE_STOP, 0 },
        { "Service", "ExecStopPost", parse_command, PHASE_STOP_POST, 0 },
        { "Service", "Restart", parse_restart_policy, 0, 0 },
        { "Service", "RestartSec", parse_usec_setting, 0, UNIT_OFFSET(restart_usec) },
        { "Service", "TimeoutStartSec", parse_usec_setting, 0, UNIT_OFFSET(timeout_start_usec) },
        { "Service", "TimeoutStopSec", parse_usec_setting, 0, UNIT_OFFSET(timeout_stop_usec) },
        { "Service", "TimeoutSec", parse_usec_setting, 0, 0 },
        { "Service", "RemainAfterExit", parse_boolean_setting, 0, UNIT_OFFSET(remain_after_exit) },
        { "Service", "Environment", parse_environment_setting, 0, UNIT_OFFSET(environment) },
        { "Service", "EnvironmentFile", parse_strv_setting, 0, UNIT_OFFSET(environment_files) },
        { "Service", "PassEnvironment", parse_strv_setting, 0, UNIT_OFFSET(pass_environment) },
        { "Service", "UnsetEnvironment", parse_strv_setting, 0, UNIT_OFFSET(unset_environment) },
        { "Service", "WorkingDirectory", parse_working_directory, 0, 0 },
        { "Service", "PIDFile", parse_string, STRING_PATH, UNIT_OFFSET(pid_file) },
        { "Service", "User", parse_string, STRING_IDENTITY, UNIT_OFFSET(user) },
        { "Service", "Group", parse_string, STRING_IDENTITY, UNIT_OFFSET(group) },
        { "Service", "ExecSearchPath", parse_strv_setting, 0, UNIT_OFFSET(exec_search_path) },
        { "Service", "Sockets", parse_service_sockets, 0, 0 },
        { "Service", "NotifyAccess", parse_notify_access, 0, 0 },
        { "Service", "BusName", parse_string, STRING_FULL, UNIT_OFFSET(bus_name) },
        { "Service", "RestartSteps", parse_unsigned_setting, 0, UNIT_OFFSET(restart_steps) },
        { "Service", "RestartMaxDelaySec", parse_usec_setting, 0, UNIT_OFFSET(restart_max_delay_usec) },
        { "Service", "WatchdogSignal", parse_signal_setting, 0, UNIT_OFFSET(watchdog_signal) },
        { "Service", "WatchdogSec", parse_usec_setting, 0, UNIT_OFFSET(watchdog_usec) },
        { "Service", "RuntimeMaxSec", parse_usec_setting, 0, UNIT_OFFSET(runtime_max_usec) },
        { "Service", "RestartMode", ignore_setting, 0, 0 },
        { "Service", "RestartPreventExitStatus", parse_exit_filter, 0, UNIT_OFFSET(prevent_exit) },
        { "Service", "RestartForceExitStatus", parse_exit_filter, 0, UNIT_OFFSET(force_exit) },
        { "Service", "SuccessExitStatus", parse_exit_filter, 0, UNIT_OFFSET(success_exit) },
        { "Service", "KillMode", parse_kill_mode, 0, 0 },
        { "Service", "ReloadSignal", parse_signal_setting, 0, UNIT_OFFSET(reload_signal) },
        { "Service", "KillSignal", parse_signal_setting, 0, UNIT_OFFSET(kill_signal) },
        { "Service", "RestartKillSignal", parse_signal_setting, 0, UNIT_OFFSET(restart_kill_signal) },
        { "Service", "SendSIGKILL", parse_boolean_setting, 0, UNIT_OFFSET(send_sigkill) },
        { "Service", "SendSIGHUP", parse_boolean_setting, 0, UNIT_OFFSET(send_sighup) },
        { "Service", "FinalKillSignal", parse_signal_setting, 0, UNIT_OFFSET(final_kill_signal) },
        { "Service", "SameProcessGroup", parse_boolean_setting, 0, UNIT_OFFSET(same_pgrp) },
        { "Service", "OOMPolicy", ignore_setting, 0, 0 },
        { "Service", "FileDescriptorStoreMax", ignore_setting, 0, 0 },
        { "Service", "StandardInput", parse_stdio, 0, UNIT_OFFSET(standard_input) },
        { "Service", "StandardOutput", parse_stdio, 0, UNIT_OFFSET(standard_output) },
        { "Service", "StandardError", parse_stdio, 0, UNIT_OFFSET(standard_error) },
        { "Service", "StateDirectory", parse_strv_setting, 0, UNIT_OFFSET(state_directories) },
        { "Service", "StateDirectoryMode", parse_mode_setting, 0, UNIT_OFFSET(state_directory_mode) },
        { "Service", "CacheDirectory", parse_strv_setting, 0, UNIT_OFFSET(cache_directories) },
        { "Service", "CacheDirectoryMode", parse_mode_setting, 0, UNIT_OFFSET(cache_directory_mode) },
        { "Service", "LogsDirectory", parse_strv_setting, 0, UNIT_OFFSET(logs_directories) },
        { "Service", "LogsDirectoryMode", parse_mode_setting, 0, UNIT_OFFSET(logs_directory_mode) },
        { "Service", "RuntimeDirectory", parse_strv_setting, 0, UNIT_OFFSET(runtime_directories) },
        { "Service", "RuntimeDirectoryPreserve", parse_boolean_setting, 0, UNIT_OFFSET(preserve_runtime) },
        { "Service", "RuntimeDirectoryMode", parse_mode_setting, 0, UNIT_OFFSET(runtime_directory_mode) },
        { "Service", "SyslogIdentifier", ignore_setting, 0, 0 },
        { "Service", "UMask", parse_mode_setting, 0, UNIT_OFFSET(file_creation_mask) },
        { "Service", "Nice", parse_execution_setting, 0, 0 },
        { "Service", "LimitNOFILE", parse_execution_setting, RLIMIT_NOFILE, 0 },
        { "Service", "LimitNPROC", parse_execution_setting, RLIMIT_NPROC, 0 },
        { "Service", "LimitCORE", parse_execution_setting, RLIMIT_CORE, 0 },
        { "Service", "SupplementaryGroups", parse_strv_setting, 0, UNIT_OFFSET(supplementary_groups) },
        { "Service", "NoNewPrivileges", ignore_setting, 0, 0 },
        { "Service", "PrivateTmp", ignore_setting, 0, 0 },
        { "Service", "PrivateDevices", ignore_setting, 0, 0 },
        { "Service", "PrivateNetwork", ignore_setting, 0, 0 },
        { "Service", "PrivateUsers", ignore_setting, 0, 0 },
        { "Service", "ProtectSystem", ignore_setting, 0, 0 },
        { "Service", "ProtectHome", ignore_setting, 0, 0 },
        { "Service", "ProtectKernelTunables", ignore_setting, 0, 0 },
        { "Service", "ProtectKernelModules", ignore_setting, 0, 0 },
        { "Service", "ProtectControlGroups", ignore_setting, 0, 0 },
        { "Service", "ReadWritePaths", ignore_setting, 0, 0 },
        { "Service", "ReadOnlyPaths", ignore_setting, 0, 0 },
        { "Service", "InaccessiblePaths", ignore_setting, 0, 0 },
        { "Service", "BindPaths", ignore_setting, 0, 0 },
        { "Service", "BindReadOnlyPaths", ignore_setting, 0, 0 },
        { "Service", "RootDirectory", ignore_setting, 0, 0 },
        { "Service", "RootImage", ignore_setting, 0, 0 },
        { "Service", "MountFlags", ignore_setting, 0, 0 },
        { "Service", "CapabilityBoundingSet", ignore_setting, 0, 0 },
        { "Service", "AmbientCapabilities", ignore_setting, 0, 0 },
        { "Service", "SystemCallFilter", ignore_setting, 0, 0 },
        { "Service", "RestrictNamespaces", ignore_setting, 0, 0 },
        { "Service", "DevicePolicy", ignore_setting, 0, 0 },
        { "Service", "DeviceAllow", ignore_setting, 0, 0 },
        { "Service", "Delegate", ignore_setting, 0, 0 },
        { "Service", "Slice", parse_string, STRING_NAME, UNIT_OFFSET(slice) },
        { "Service", "CPUAccounting", ignore_setting, 0, 0 },
        { "Service", "MemoryAccounting", ignore_setting, 0, 0 },
        { "Service", "TasksAccounting", ignore_setting, 0, 0 },
        { "Service", "IPAccounting", ignore_setting, 0, 0 },
        { "Service", "CPUWeight", ignore_setting, 0, 0 },
        { "Service", "CPUQuota", ignore_setting, 0, 0 },
        { "Service", "MemoryMax", ignore_setting, 0, 0 },
        { "Service", "MemoryHigh", ignore_setting, 0, 0 },
        { "Service", "MemoryLimit", ignore_setting, 0, 0 },
        { "Service", "TasksMax", ignore_setting, 0, 0 },
        { "Service", "PAMName", ignore_setting, 0, 0 },
        { "Service", "SELinuxContext", ignore_setting, 0, 0 },
        { "Service", "AppArmorProfile", ignore_setting, 0, 0 },
        { "Service", "SmackProcessLabel", ignore_setting, 0, 0 },

        { "Socket", "Slice", parse_string, STRING_NAME, UNIT_OFFSET(slice) },
        { "Socket", "ListenStream", parse_socket_listen, 0, 0 },
        { "Socket", "ListenDatagram", parse_socket_listen, 0, 0 },
        { "Socket", "ListenSequentialPacket", parse_socket_listen, 0, 0 },
        { "Socket", "ListenFIFO", parse_socket_listen, 0, 0 },
        { "Socket", "Service", parse_string, STRING_NAME, UNIT_OFFSET(socket_service) },
        { "Socket", "Accept", parse_boolean_setting, 0, UNIT_OFFSET(accept) },
        { "Socket", "SocketMode", parse_mode_setting, 0, UNIT_OFFSET(socket_mode) },
        { "Socket", "MaxConnectionsPerSource", parse_unsigned_setting, 0, UNIT_OFFSET(max_connections_per_source) },
        { "Socket", "MaxConnections", parse_unsigned_setting, 0, UNIT_OFFSET(max_connections) },
        { "Socket", "TriggerLimitIntervalSec", parse_usec_setting, 0, UNIT_OFFSET(trigger_interval) },
        { "Socket", "TriggerLimitBurst", parse_unsigned_setting, 0, UNIT_OFFSET(trigger_burst) },
        { "Socket", "Backlog", parse_unsigned_setting, 0, UNIT_OFFSET(backlog) },
        { "Socket", "RemoveOnStop", parse_boolean_setting, 0, UNIT_OFFSET(remove_on_stop) },
        { "Socket", "ExecStartPre", parse_command, PHASE_START_PRE, 0 },
        { "Socket", "ExecStartPost", parse_command, PHASE_START_POST, 0 },
        { "Socket", "ExecStopPre", parse_command, PHASE_STOP, 0 },
        { "Socket", "ExecStopPost", parse_command, PHASE_STOP_POST, 0 },
        { "Socket", "BindIPv6Only", ignore_setting, 0, 0 },
        { "Socket", "FreeBind", ignore_setting, 0, 0 },
        { "Socket", "ReusePort", ignore_setting, 0, 0 },
        { "Socket", "PassCredentials", parse_boolean_setting, 0, UNIT_OFFSET(pass_credentials) },
        { "Socket", "Symlinks", parse_strv_setting, 0, UNIT_OFFSET(symlinks) },
        { "Socket", "PassSecurity", ignore_setting, 0, 0 },
        { "Socket", "SocketUser", parse_string, STRING_IDENTITY, UNIT_OFFSET(socket_user) },
        { "Socket", "SocketGroup", parse_string, STRING_IDENTITY, UNIT_OFFSET(socket_group) },

        { "Timer", "OnCalendar", parse_timer_setting, 0, 0 },
        { "Timer", "OnActiveSec", parse_timer_setting, 0, 0 },
        { "Timer", "OnBootSec", parse_timer_setting, 0, 0 },
        { "Timer", "OnStartupSec", parse_timer_setting, 0, 0 },
        { "Timer", "OnUnitActiveSec", parse_timer_setting, 0, 0 },
        { "Timer", "OnUnitInactiveSec", parse_timer_setting, 0, 0 },
        { "Timer", "Unit", parse_string, STRING_NAME, UNIT_OFFSET(timer_unit) },
        { "Timer", "Persistent", parse_boolean_setting, 0, UNIT_OFFSET(timer_persistent) },
        { "Timer", "RemainAfterElapse", parse_boolean_setting, 0, UNIT_OFFSET(timer_remain_after_elapse) },
        { "Timer", "AccuracySec", parse_usec_setting, 0, UNIT_OFFSET(timer_accuracy_usec) },
        { "Timer", "FixedRandomDelay", parse_boolean_setting, 0, UNIT_OFFSET(fixed_random_delay) },
        { "Timer", "RandomizedDelaySec", parse_usec_setting, 0, UNIT_OFFSET(timer_random_usec) },
        { "Timer", "WakeSystem", ignore_setting, 0, 0 },

        { "Path", "PathExists", parse_path_setting, 0, 0 },
        { "Path", "PathExistsGlob", parse_path_setting, 0, 0 },
        { "Path", "PathChanged", parse_path_setting, 0, 0 },
        { "Path", "PathModified", parse_path_setting, 0, 0 },
        { "Path", "DirectoryNotEmpty", parse_path_setting, 0, 0 },
        { "Path", "Unit", parse_string, STRING_NAME, UNIT_OFFSET(path_unit) },
        { "Path", "MakeDirectory", parse_boolean_setting, 0, UNIT_OFFSET(path_make_directory) },
        { "Path", "TriggerLimitIntervalSec", parse_usec_setting, 0, UNIT_OFFSET(trigger_interval) },
        { "Path", "TriggerLimitBurst", parse_unsigned_setting, 0, UNIT_OFFSET(trigger_burst) },
        { "Path", "DirectoryMode", parse_mode_setting, 0, UNIT_OFFSET(path_directory_mode) },

        { "Install", "Alias", parse_install_strv, 0, UNIT_OFFSET(aliases) },
        { "Install", "WantedBy", parse_install_strv, 0, UNIT_OFFSET(wanted_by) },
        { "Install", "RequiredBy", parse_install_strv, 0, UNIT_OFFSET(required_by) },
        { "Install", "Also", parse_install_strv, 0, UNIT_OFFSET(also) },
        { "Install", "DefaultInstance", parse_string, STRING_FULL, UNIT_OFFSET(default_instance) },
        { "Install", "UpheldBy", ignore_setting, 0, 0 },
        {}
};

static int parse_one_file(Unit *u, const char *path) {
        return config_parse(u->name, path, NULL, unit_sections,
                            unit_item_table_lookup, config_items,
                            CONFIG_PARSE_WARN, u, NULL);
}

/* Expand individual tokens once, leaving $VAR expansion to spawn. */
static void unit_expand_commands(Unit *u) {
        for (CommandPhase p = 0; p < _PHASE_MAX; p++)
                for (Command **link = &u->commands[p]; *link;) {
                        Command *c = *link;
                        _cleanup_free_ char *path = NULL;
                        int r;

                        r = unit_specifier_printf(u, c->path, PATH_MAX, &path);
                        if (r >= 0)
                                STRV_FOREACH(a, c->argv) {
                                        _cleanup_free_ char *arg = NULL;

                                        r = unit_specifier_printf(u, *a, SIZE_MAX, &arg);
                                        if (r < 0)
                                                break;
                                        free_and_replace(*a, arg);
                                }
                        if (r < 0) {
                                log_warning_errno(r, "%s: cannot expand specifiers, ignoring command %s: %m", u->name, c->path);
                                *link = c->next;
                                c->next = NULL;
                                command_free(c);
                                continue;
                        }
                        free_and_replace(c->path, path);
                        link = &c->next;
                }
}

static int find_fragment(Unit *u, char **ret) {
        STRV_FOREACH(path, u->manager->unit_paths) {
                _cleanup_free_ char *candidate = NULL;
                struct stat st;

                candidate = path_join(*path, u->name);
                if (!candidate)
                        return -ENOMEM;
                if (lstat(candidate, &st) < 0) {
                        if (errno == ENOENT || errno == ENOTDIR)
                                continue;
                        return -errno;
                }
                if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
                        continue;
                return free_and_strdup(ret, candidate);
        }

        if (unit_name_is_valid(u->name, UNIT_NAME_INSTANCE)) {
                _cleanup_free_ char *template = NULL;
                int r;

                r = unit_name_template(u->name, &template);
                if (r >= 0) {
                        STRV_FOREACH(path, u->manager->unit_paths) {
                                _cleanup_free_ char *candidate = path_join(*path, template);
                                if (!candidate)
                                        return -ENOMEM;
                                if (access(candidate, F_OK) >= 0)
                                        return free_and_strdup(ret, candidate);
                        }
                }
        }
        return 0;
}

int unit_load(Unit *u) {
        return unit_load_path(u, NULL);
}

int unit_load_path(Unit *u, const char *path) {
        _cleanup_strv_free_ char **dropins = NULL;
        int r;

        unit_reset_config(u);
        u->fragment_path = mfree(u->fragment_path);
        r = path ? free_and_strdup(&u->fragment_path, path) : find_fragment(u, &u->fragment_path);
        if (r < 0) {
                u->load_state = UNIT_ERROR;
                u->load_error = strdup(strerror(-r));
                return u->load_error ? r : -ENOMEM;
        }
        if (!u->fragment_path && u->type != UNIT_SLICE) {
                u->load_state = UNIT_NOT_FOUND;
                return 0;
        }
        struct stat st;
        u->config_timestamp = now(CLOCK_REALTIME);
        if (u->fragment_path && stat(u->fragment_path, &st) >= 0 &&
            null_or_empty(&st)) {
                u->load_state = UNIT_MASKED;
                return 0;
        }

        r = unit_file_find_dropin_paths(NULL, u->manager->unit_paths, NULL,
                                        ".d", ".conf", u->name, NULL, &dropins);
        if (r < 0)
                goto bad;
        if (u->fragment_path) {
                r = parse_one_file(u, u->fragment_path);
                if (r < 0)
                        goto bad;
        }
        u->dropin_paths = strv_copy(dropins);
        STRV_FOREACH(path, dropins) {
                r = parse_one_file(u, *path);
                if (r < 0)
                        goto bad;
        }

        dropins = strv_free(dropins);
        unit_expand_commands(u);

        r = unit_file_find_dropin_paths(NULL, u->manager->unit_paths, NULL,
                                        ".wants", NULL, u->name, NULL, &dropins);
        if (r >= 0)
                STRV_FOREACH(path, dropins) {
                        _cleanup_free_ char *base = NULL;
                        r = path_extract_filename(*path, &base);
                        if (r >= 0)
                                (void) unit_add_dependency(u, DEP_WANTS, base);
                }
        dropins = strv_free(dropins);
        r = unit_file_find_dropin_paths(NULL, u->manager->unit_paths, NULL,
                                        ".requires", NULL, u->name, NULL, &dropins);
        if (r >= 0)
                STRV_FOREACH(path, dropins) {
                        _cleanup_free_ char *base = NULL;
                        r = path_extract_filename(*path, &base);
                        if (r >= 0)
                                (void) unit_add_dependency(u, DEP_REQUIRES, base);
                }

        r = unit_validate_settings(u);
        if (r < 0 && u->load_state != UNIT_BAD_SETTING)
                goto bad;
        return r;

bad:
        u->load_state = UNIT_BAD_SETTING;
        free_and_strdup(&u->load_error, strerror(-r));
        return r;
}

bool unit_needs_reload(Unit *u) {
        _cleanup_strv_free_ char **paths = NULL;
        struct stat st;

        if (u->transient || (!u->fragment_path && u->type != UNIT_SLICE))
                return false;
        _cleanup_free_ char *fragment = NULL;
        if (find_fragment(u, &fragment) < 0 || !streq_ptr(fragment, u->fragment_path))
                return true;
        if (u->fragment_path && (stat(u->fragment_path, &st) < 0 || timespec_load(&st.st_ctim) > u->config_timestamp))
                return true;
        if (unit_file_find_dropin_paths(NULL, u->manager->unit_paths, NULL,
                                        ".d", ".conf", u->name, NULL, &paths) < 0 ||
            !strv_equal(paths, u->dropin_paths))
                return true;
        STRV_FOREACH(path, paths)
                if (stat(*path, &st) < 0 || timespec_load(&st.st_ctim) > u->config_timestamp)
                        return true;
        return false;
}
