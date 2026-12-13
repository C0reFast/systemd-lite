/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* D-Bus compatibility layer: org.freedesktop.systemd1 on the private socket
 * (and, when available, on the container's system bus). Signatures follow
 * vendor/systemd/man/org.freedesktop.systemd1.xml. */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <inttypes.h>
#include <signal.h>
#include <unistd.h>

#include "alloc-util.h"
#include "architecture.h"
#include "bus-common-errors.h"
#include "bus-internal.h"
#include "bus-label.h"
#include "dirent-util.h"
#include "env-util.h"
#include "fd-util.h"
#include "fileio.h"
#include "format-util.h"
#include "glob-util.h"
#include "log.h"
#include "mkdir.h"
#include "parse-util.h"
#include "path-util.h"
#include "process-util.h"
#include "set.h"
#include "signal-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "dbus-internal.h"

/* --- manager methods --------------------------------------------------------- */

static int reply_unit_info(sd_bus_message *reply, Unit *u) {
        return sd_bus_message_append(
                        reply, "(ssssssouso)",
                        u->name,
                        u->description ?: u->name,
                        unit_load_state_to_string(u->load_state),
                        unit_active_state_to_string(u->active_state),
                        u->substate ?: "dead",
                        "",
                        u->bus_path,
                        u->job && !u->job->finished ? u->job->id : 0,
                        u->job && !u->job->finished ? job_kind_to_string(u->job->kind) : "",
                        u->job && !u->job->finished ? u->job->path : "/");
}

static int method_get_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_get_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return sd_bus_reply_method_return(message, "o", u->bus_path);
}

static int method_load_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s.", name);
        return sd_bus_reply_method_return(message, "o", u->bus_path);
}

static int method_start_unit_generic(
                sd_bus_message *message,
                Manager *m,
                JobKind kind,
                sd_bus_error *error) {

        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s.", name);
        return unit_method_start_generic(message, u, kind, error);
}

static int method_start_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_START, error);
}
static int method_stop_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_STOP, error);
}
static int method_reload_or_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RELOAD_OR_RESTART, error);
}
static int method_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RESTART, error);
}
static int method_reload_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RELOAD, error);
}
static int method_reload_or_try_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RELOAD_OR_TRY_RESTART, error);
}
static int method_try_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_TRY_RESTART, error);
}

static int method_list_units_generic(
                sd_bus_message *message,
                Manager *m,
                char **states,
                char **patterns,
                sd_bus_error *error _unused_) {

        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(ssssssouso)");
        if (r < 0)
                return r;
        for (Unit *u = m->units; u; u = u->next) {
                /* A previous negative lookup may now be an alias. */
                if (manager_get_unit(m, u->name) != u)
                        continue;
                if (!strv_isempty(states) &&
                    !strv_contains(states, unit_active_state_to_string(u->active_state)) &&
                    !strv_contains(states, unit_load_state_to_string(u->load_state)) &&
                    !strv_contains(states, u->substate))
                        continue;
                if (!strv_isempty(patterns)) {
                        bool match = false;
                        STRV_FOREACH(p, patterns)
                                if (string_is_glob(*p) ? fnmatch(*p, u->name, 0) == 0 : streq(*p, u->name)) {
                                        match = true;
                                        break;
                                }
                        if (!match)
                                continue;
                }
                r = reply_unit_info(reply, u);
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_list_units(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_list_units_generic(message, userdata, NULL, NULL, error);
}

static int method_list_units_filtered(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        _cleanup_strv_free_ char **states = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &states);
        if (r < 0)
                return r;
        return method_list_units_generic(message, userdata, states, NULL, error);
}

static int method_list_units_by_patterns(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        _cleanup_strv_free_ char **states = NULL, **patterns = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &states);
        if (r < 0)
                return r;
        r = sd_bus_message_read_strv(message, &patterns);
        if (r < 0)
                return r;
        return method_list_units_generic(message, userdata, states, patterns, error);
}

static int method_list_units_by_names(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **names = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &names);
        if (r < 0)
                return r;
        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(ssssssouso)");
        if (r < 0)
                return r;
        STRV_FOREACH(n, names) {
                Unit *u = manager_load_unit(m, *n);
                if (!u)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s", *n);
                r = reply_unit_info(reply, u);
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_list_unit_files_generic(
                sd_bus_message *message,
                Manager *m,
                char **states,
                char **patterns,
                sd_bus_error *error _unused_) {

        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        _cleanup_set_free_ Set *seen = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(ss)");
        if (r < 0)
                return r;
        STRV_FOREACH(dir, m->unit_paths) {
                _cleanup_closedir_ DIR *d = opendir(*dir);

                if (!d)
                        continue;
                FOREACH_DIRENT(de, d, break) {
                        _cleanup_free_ char *state = NULL, *full = NULL;
                        Unit *u;

                        if (!unit_name_is_valid(de->d_name, UNIT_NAME_ANY))
                                continue;
                        if (set_contains(seen, de->d_name))
                                continue;
                        full = path_join(*dir, de->d_name);
                        if (!full)
                                return -ENOMEM;
                        u = manager_load_unit(m, de->d_name);
                        if (!u)
                                continue;
                        (void) unit_file_state(u, &state);
                        if (!strv_isempty(states) && !strv_contains(states, state ?: ""))
                                continue;
                        if (!strv_isempty(patterns)) {
                                bool match = false;
                                STRV_FOREACH(p, patterns)
                                        if (string_is_glob(*p) ? fnmatch(*p, de->d_name, 0) == 0 :
                                                                 streq(*p, de->d_name)) {
                                                match = true;
                                                break;
                                        }
                                if (!match)
                                        continue;
                        }
                        if (set_put_strdup(&seen, de->d_name) < 0)
                                return -ENOMEM;
                        r = sd_bus_message_append(reply, "(ss)", full, state ?: "unknown");
                        if (r < 0)
                                return r;
                }
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_list_unit_files(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_list_unit_files_generic(message, userdata, NULL, NULL, error);
}

static int method_list_unit_files_by_patterns(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        _cleanup_strv_free_ char **states = NULL, **patterns = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &states);
        if (r < 0)
                return r;
        r = sd_bus_message_read_strv(message, &patterns);
        if (r < 0)
                return r;
        return method_list_unit_files_generic(message, userdata, states, patterns, error);
}

static int method_get_unit_file_state(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_free_ char *state = NULL, *base = NULL;
        const char *file;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &file);
        if (r < 0)
                return r;
        r = path_extract_filename(file, &base);
        if (r < 0)
                base = strdup(file);
        u = manager_load_unit(m, base ?: file);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not found.", file);
        (void) unit_file_state(u, &state);
        return sd_bus_reply_method_return(message, "s", state ?: "");
}

static int method_get_unit_processes(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return unit_method_get_processes(message, u, error);
}

static int method_subscribe(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        BusContext *c = m->bus;
        int r;

        if (c && sd_bus_message_get_bus(message) == c->api_bus) {
                if (!c->subscribed) {
                        r = sd_bus_track_new(c->api_bus, &c->subscribed, NULL, NULL);
                        if (r < 0)
                                return r;
                }
                r = sd_bus_track_add_sender(c->subscribed, message);
                if (r < 0)
                        return r;
                if (r == 0)
                        return sd_bus_error_set(error, BUS_ERROR_ALREADY_SUBSCRIBED,
                                                "Client is already subscribed.");
        }
        return sd_bus_reply_method_return(message, NULL);
}

static int method_unsubscribe(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        BusContext *c = m->bus;
        int r;

        if (c && c->subscribed && sd_bus_message_get_bus(message) == c->api_bus) {
                r = sd_bus_track_remove_sender(c->subscribed, message);
                if (r < 0)
                        return r;
                if (r == 0)
                        return sd_bus_error_set(error, BUS_ERROR_ALREADY_SUBSCRIBED,
                                                "Client is not subscribed.");
        }
        return sd_bus_reply_method_return(message, NULL);
}

static int method_reload(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);
        int r;

        r = manager_reload(m);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_get_default_target(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_free_ char *target = find_default_target(m);
        if (!target)
                return -ENOMEM;
        return sd_bus_reply_method_return(message, "s", target);
}

/* --- manager environment block ----------------------------------------------
 * method_set_environment()/method_unset_environment()/
 * method_unset_and_set_environment() in the pinned src/core/dbus-manager.c.
 * The block is passed to services spawned afterwards (manager.c
 * unit_build_environment) and reported by the Environment property. */

static int method_set_environment(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **plus = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &plus);
        if (r < 0)
                return r;
        if (!strv_env_is_valid(plus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid environment assignments");
        r = manager_environment_modify(m, NULL, plus);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_unset_environment(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **minus = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &minus);
        if (r < 0)
                return r;
        if (!strv_env_name_or_assignment_is_valid(minus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                        "Invalid environment variable names or assignments");
        r = manager_environment_modify(m, minus, NULL);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_unset_and_set_environment(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **minus = NULL, **plus = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &minus);
        if (r < 0)
                return r;
        r = sd_bus_message_read_strv(message, &plus);
        if (r < 0)
                return r;
        if (!strv_env_name_or_assignment_is_valid(minus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                        "Invalid environment variable names or assignments");
        if (!strv_env_is_valid(plus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid environment assignments");
        r = manager_environment_modify(m, minus, plus);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_set_activation_environment(
                sd_bus_message *message,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        int r;

        /* No activation is performed by the manager itself; accept and
         * discard so the broker's forwarding call does not fail. */
        r = sd_bus_message_skip(message, "a{ss}");
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_ref_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        const char *name;
        int r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        Unit *u = manager_get_unit(userdata, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        r = streq(sd_bus_message_get_member(message), "RefUnit") ?
                bus_unit_add_ref(u, message) : bus_unit_remove_ref(u, message);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_set_unit_properties(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_free_ char *dir = NULL, *base = NULL, *content = NULL;
        _cleanup_close_ int fd = -EBADF;
        const char *name;
        int runtime, r;

        r = sd_bus_query_sender_privilege(message, -1);
        if (r <= 0)
                return r < 0 ? r : -EACCES;
        r = sd_bus_message_read(message, "sb", &name, &runtime);
        if (r < 0)
                return r;
        if (!unit_name_is_valid(name, UNIT_NAME_PLAIN|UNIT_NAME_INSTANCE))
                return -EINVAL;
        Unit *u = manager_load_unit(m, name);
        if (!u || u->load_state != UNIT_LOADED)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        if (u->type != UNIT_SERVICE || u->transient)
                return -EOPNOTSUPP;

        usec_t restart = u->restart_usec, start = u->timeout_start_usec, stop = u->timeout_stop_usec;

        r = sd_bus_message_enter_container(message, 'a', "(sv)");
        if (r < 0)
                return r;
        int remain = -1;
        bool changed[3] = {};
        while ((r = sd_bus_message_enter_container(message, 'r', "sv")) > 0) {
                const char *key;
                r = sd_bus_message_read(message, "s", &key);
                if (r < 0)
                        return r;
                if (streq(key, "RemainAfterExit")) {
                        r = sd_bus_message_read(message, "v", "b", &remain);
                        if (r <= 0)
                                return r < 0 ? r : -EINVAL;
                        r = sd_bus_message_exit_container(message);
                        if (r < 0)
                                return r;
                        continue;
                }
                usec_t *value = streq(key, "RestartUSec") ? &restart :
                                streq(key, "TimeoutStartUSec") ? &start :
                                streq(key, "TimeoutStopUSec") ? &stop : NULL;
                if (!value)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_PROPERTY_READ_ONLY, "Unsupported property %s.", key);
                r = sd_bus_message_read(message, "v", "t", value);
                if (r <= 0)
                        return r < 0 ? r : -EINVAL;
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        return r;
                changed[value == &restart ? 0 : value == &start ? 1 : 2] = true;
        }
        if (r < 0)
                return r;
        r = sd_bus_message_exit_container(message);
        if (r < 0)
                return r;
        if (remain < 0 && !changed[0] && !changed[1] && !changed[2])
                return sd_bus_reply_method_return(message, NULL);

        base = manager_unit_config_path(m, runtime);
        if (!base)
                return -ENOMEM;
        dir = strjoin(base, "/", u->name, ".d");
        if (!dir)
                return -ENOMEM;
        r = mkdir_p(dir, 0755);
        if (r < 0)
                return r;
        fd = open(dir, O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if (fd < 0)
                return -errno;
        /* Preserve previously set keys, without pinning unrelated fragment
         * defaults. Do not overwrite a user-provided drop-in of the same name. */
        _cleanup_close_ int old = openat(fd, SL_PROPERTIES_FILE, O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        _cleanup_free_ char *previous = NULL;
        if (old >= 0) {
                _cleanup_fclose_ FILE *f = NULL;
                struct stat st;
                if (fstat(old, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size > 1024)
                        return -EINVAL;
                r = take_fdopen_unlocked(&old, "r", &f);
                if (r < 0)
                        return r;
                r = read_full_stream(f, &previous, NULL);
                if (r < 0)
                        return r;
                if (!startswith(previous, SL_PROPERTIES_HEADER))
                        return -EEXIST;
        } else if (errno != ENOENT)
                return -errno;

        const char *keys[] = { "RestartSec=", "TimeoutStartSec=", "TimeoutStopSec=" };
        usec_t values[] = { restart, start, stop };
        _cleanup_strv_free_ char **settings = NULL;
        for (size_t i = 0; i < ELEMENTSOF(keys); i++) {
                if (!changed[i]) {
                        const char *v = previous ? find_line_startswith(previous, keys[i]) : NULL;
                        if (!v)
                                continue;
                        _cleanup_free_ char *line = strndup(v, strcspn(v, "\n"));
                        if (!line || parse_sec(line, values + i) < 0)
                                return -EINVAL;
                }
                if (strv_extendf(&settings, "%s%" PRIu64 "us", keys[i], values[i]) < 0)
                        return -ENOMEM;
        }
        if (remain >= 0 || (previous && find_line_startswith(previous, "RemainAfterExit="))) {
                bool value = remain >= 0 ? remain : u->remain_after_exit;
                if (strv_extendf(&settings, "RemainAfterExit=%s", value ? "yes" : "no") < 0)
                        return -ENOMEM;
        }
        _cleanup_free_ char *body = strv_join(settings, "\n");
        if (!body)
                return -ENOMEM;
        content = strjoin(SL_PROPERTIES_HEADER, body);
        if (!content)
                return -ENOMEM;
        r = write_string_file_at(fd, SL_PROPERTIES_FILE, content, WRITE_STRING_FILE_CREATE|WRITE_STRING_FILE_ATOMIC);
        if (r < 0)
                return r;
        if (remain >= 0)
                u->remain_after_exit = remain;
        u->restart_usec = restart;
        u->timeout_start_usec = start;
        u->timeout_stop_usec = stop;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_enable_unit_files_generic(
                sd_bus_message *message,
                Manager *m,
                bool disable,
                sd_bus_error *error) {

        _cleanup_strv_free_ char **files = NULL;
        UnitFileChange *changes = NULL;
        size_t n_changes = 0;
        bool runtime = false, force = false, install_info = false;
        int r;

        r = sd_bus_query_sender_privilege(message, -1);
        if (r < 0)
                return sd_bus_error_set_errno(error, r);
        if (r == 0)
                return sd_bus_error_set(error, SD_BUS_ERROR_ACCESS_DENIED,
                                        "Access denied to unit file management.");

        const char *method = sd_bus_message_get_member(message);
        bool set_default = streq(method, "SetDefaultTarget");
        bool unmask = streq(method, "UnmaskUnitFiles");

        if (set_default) {
                const char *name;
                int replace;
                r = sd_bus_message_read(message, "sb", &name, &replace);
                if (r < 0)
                        return r;
                force = replace;
                r = strv_extend(&files, name);
        } else
                r = sd_bus_message_read_strv(message, &files);
        if (r < 0)
                return r;
        if (sd_bus_message_is_method_call(message, NULL, "EnableUnitFilesWithFlags") ||
            sd_bus_message_is_method_call(message, NULL, "DisableUnitFilesWithFlags") ||
            sd_bus_message_is_method_call(message, NULL, "DisableUnitFilesWithFlagsAndInstallInfo")) {
                uint64_t flags;
                r = sd_bus_message_read(message, "t", &flags);
                if (r < 0)
                        return r;
                if ((flags & ~7ULL) != 0 || (flags & 4ULL))
                        return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                                "Unsupported unit file flags.");
                runtime = flags & 1ULL;
                force = flags & 2ULL;
        } else if (!set_default && !streq(method, "RevertUnitFiles")) {
                if (streq(method, "PresetUnitFilesWithMode")) {
                        const char *mode;
                        r = sd_bus_message_read(message, "s", &mode);
                        if (r < 0)
                                return r;
                        if (streq(mode, "enable-only"))
                                method = "PresetUnitFilesEnable";
                        else if (streq(mode, "disable-only"))
                                method = "PresetUnitFilesDisable";
                        else if (!streq(mode, "full"))
                                return -EINVAL;
                }
                int runtime_int, force_int = 0;
                r = disable || unmask ? sd_bus_message_read(message, "b", &runtime_int) :
                              sd_bus_message_read(message, "bb", &runtime_int, &force_int);
                if (r < 0)
                        return r;
                runtime = runtime_int;
                force = force_int;
        }

        if (disable)
                r = manager_disable_unit_files(m, files, runtime, &install_info, &changes, &n_changes);
        else
                r = manager_install_unit_files(m, method, files, runtime, force, &install_info,
                                              &changes, &n_changes);
        if (r < 0) {
                unit_file_changes_free(changes, n_changes);
                return sd_bus_error_set_errnof(error, r, "Failed to %s unit files: %m",
                                               disable ? "disable" : "enable");
        }

        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                goto fail;
        if ((!disable && !unmask && !set_default && !STR_IN_SET(method, "MaskUnitFiles", "LinkUnitFiles", "RevertUnitFiles")) ||
            sd_bus_message_is_method_call(message, NULL,
                                                       "DisableUnitFilesWithFlagsAndInstallInfo")) {
                r = sd_bus_message_append(reply, "b", install_info);
                if (r < 0)
                        goto fail;
        }
        r = sd_bus_message_open_container(reply, 'a', "(sss)");
        if (r < 0)
                goto fail;
        for (size_t i = 0; i < n_changes; i++) {
                r = sd_bus_message_append(reply, "(sss)", changes[i].type,
                                          changes[i].path, streq(changes[i].type, "unlink") ? "" : changes[i].source ?: "");
                if (r < 0)
                        goto fail;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                goto fail;
        r = sd_bus_send(NULL, reply, NULL);
        if (r < 0)
                goto fail;
        if (n_changes > 0) {
                (void) manager_reload(m);
                bus_emit_all(m, "/org/freedesktop/systemd1",
                             "org.freedesktop.systemd1.Manager", "UnitFilesChanged", "");
        }
        unit_file_changes_free(changes, n_changes);
        return 0;
fail:
        unit_file_changes_free(changes, n_changes);
        return r;
}

static int method_enable_unit_files(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_enable_unit_files_generic(message, userdata, false, error);
}

static int method_disable_unit_files(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_enable_unit_files_generic(message, userdata, true, error);
}

static int method_reset_failed_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_get_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return unit_method_reset_failed(message, u, error);
}

/* method_kill_unit() in the pinned src/core/dbus-manager.c: dispatch to the
 * unit's Kill handler without loading the unit (systemctl kill). */
static int method_kill_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_get_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return unit_method_kill(message, u, error);
}

static int method_reset_failed(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);

        for (Unit *u = m->units; u; u = u->next)
                unit_reset_failed(u);
        return sd_bus_reply_method_return(message, NULL);
}

static int method_get_job(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        uint32_t id;
        int r;

        r = sd_bus_message_read(message, "u", &id);
        if (r < 0)
                return r;
        for (Job *j = m->jobs; j; j = j->next)
                if (j->id == id && !j->finished)
                        return sd_bus_reply_method_return(message, "o", j->path);
        return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_JOB, "Job %u not found.", id);
}

static int method_list_jobs(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(usssoo)");
        if (r < 0)
                return r;
        for (Job *j = m->jobs; j; j = j->next) {
                if (j->finished)
                        continue;
                r = sd_bus_message_append(reply, "(usssoo)", j->id, j->unit->name,
                                          job_kind_to_string(j->kind), job_is_waiting(j) ? "waiting" : "running",
                                          j->unit->bus_path, j->path);
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_clear_jobs(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);

        for (Unit *u = m->units; u; u = u->next) {
                Job *j = u->job;
                if (j && job_is_waiting(j))
                        manager_finish_job(m, u, "canceled");
                else if (!j)
                        u->deferred_stop = false; /* Implicit PartOf and conflict stops. */
        }
        return sd_bus_reply_method_return(message, NULL);
}

static int method_cancel_job(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        uint32_t id;
        int r;

        r = sd_bus_message_read(message, "u", &id);
        if (r < 0)
                return r;
        for (Job *j = m->jobs; j; j = j->next)
                if (j->id == id && !j->finished) {
                        if (job_is_waiting(j))
                                manager_finish_job(m, j->unit, "canceled");
                        return sd_bus_reply_method_return(message, NULL);
                }
        return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_JOB, "Job %u not found.", id);
}

/* --- manager properties ------------------------------------------------------- */

static int mgr_prop_s(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        const char *v = "";

        if (streq(property, "Version"))
                v = "257 (systemd-lite)";
        else if (streq(property, "Features"))
                v = "-CGROUP -NAMESPACES";
        else if (streq(property, "Architecture"))
                v = architecture_to_string(native_architecture());
        else if (streq(property, "SystemState")) {
                v = m->shutting_down ? "stopping" : m->starting ? "starting" : "running";
                if (!m->shutting_down && !m->starting)
                        for (Unit *u = m->units; u; u = u->next)
                                if (u->active_state == UNIT_FAILED) {
                                        v = "degraded";
                                        break;
                                }
        } else if (streq(property, "ControlGroup"))
                v = "";
        else if (streq(property, "LogLevel"))
                v = "info";
        else if (streq(property, "LogTarget"))
                v = "console";
        else if (streq(property, "DefaultStandardOutput"))
                v = "inherit";
        else if (streq(property, "DefaultStandardError"))
                v = "inherit";
        else if (streq(property, "DefaultMemoryPressureWatch"))
                v = "auto";
        return sd_bus_message_append(reply, "s", v);
}

static int mgr_prop_u(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        uint32_t v = 0;

        if (streq(property, "NNames")) {
                for (Unit *u = m->units; u; u = u->next)
                        v++;
        } else if (streq(property, "NFailedUnits")) {
                for (Unit *u = m->units; u; u = u->next)
                        if (u->active_state == UNIT_FAILED)
                                v++;
        } else if (streq(property, "NJobs"))
                v = m->n_jobs;
        else if (streq(property, "DefaultStartLimitBurst"))
                v = 5;
        return sd_bus_message_append(reply, "u", v);
}

static int mgr_prop_t(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        uint64_t v = 0;

        if (streq(property, "UserspaceTimestamp"))
                v = m->startup_timestamp;
        else if (streq(property, "UserspaceTimestampMonotonic"))
                v = m->startup_monotonic;
        else if (streq(property, "DefaultTimeoutStartUSec") || streq(property, "DefaultTimeoutStopUSec") ||
                 streq(property, "DefaultTimeoutAbortUSec"))
                v = 90 * USEC_PER_SEC;
        else if (streq(property, "DefaultRestartUSec"))
                v = 100 * USEC_PER_MSEC;
        else if (streq(property, "DefaultStartLimitIntervalUSec"))
                v = 10 * USEC_PER_SEC;
        else if (streq(property, "DefaultTimerAccuracyUSec"))
                v = USEC_PER_SEC;
        else if (streq(property, "DefaultTasksMax"))
                v = UINT64_MAX;
        return sd_bus_message_append(reply, "t", v);
}

static int mgr_prop_b(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "b", false);
}

static int mgr_prop_y(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "y", (uint8_t) 0);
}

static int mgr_prop_d(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "d", 0.0);
}

static int mgr_prop_unit_path(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        return append_strv(reply, m->unit_paths);
}

static int mgr_prop_environment(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        return append_strv(reply, m->environment);
}

/* --- job object ---------------------------------------------------------------- */

int job_find(
                sd_bus *bus _unused_,
                const char *path,
                const char *interface _unused_,
                void *userdata,
                void **found,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        const char *p;
        uint32_t id;

        p = startswith(path, "/org/freedesktop/systemd1/job/");
        if (!p)
                return 0;
        if (safe_atou32(p, &id) < 0)
                return 0;
        for (Job *j = m->jobs; j; j = j->next)
                if (j->id == id) {
                        *found = j;
                        return 1;
                }
        return 0;
}

static int job_prop_id(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "u", j->id);
}

static int job_prop_unit(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "(so)", j->unit->name, j->unit->bus_path);
}

static int job_prop_type(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "s", job_kind_to_string(j->kind));
}

static int job_prop_state(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "s", j->finished ? "done" : job_is_waiting(j) ? "waiting" : "running");
}

static int job_method_cancel(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Job *j = ASSERT_PTR(userdata);
        if (!j->finished && job_is_waiting(j))
                manager_finish_job(j->manager, j->unit, "canceled");
        return sd_bus_reply_method_return(message, NULL);
}

const sd_bus_vtable bus_manager_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD_WITH_ARGS("GetUnit", SD_BUS_ARGS("s", name), SD_BUS_RESULT("o", unit),
                                method_get_unit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("LoadUnit", SD_BUS_ARGS("s", name), SD_BUS_RESULT("o", unit),
                                method_load_unit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("StartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_start_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("StopUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_stop_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("RestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_reload_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("TryRestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_try_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrRestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_reload_or_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrTryRestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_reload_or_try_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ResetFailedUnit", SD_BUS_ARGS("s", name), SD_BUS_NO_RESULT,
                                method_reset_failed_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("KillUnit", SD_BUS_ARGS("s", name, "s", whom, "i", signal), SD_BUS_NO_RESULT,
                                method_kill_unit, 0),
        SD_BUS_METHOD("ResetFailed", NULL, NULL, method_reset_failed, 0),
        SD_BUS_METHOD_WITH_ARGS("GetJob", SD_BUS_ARGS("u", id), SD_BUS_RESULT("o", job),
                                method_get_job, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("CancelJob", SD_BUS_ARGS("u", id), SD_BUS_NO_RESULT,
                                method_cancel_job, 0),
        SD_BUS_METHOD("ClearJobs", NULL, NULL, method_clear_jobs, 0),
        SD_BUS_METHOD("ListUnits", NULL, "a(ssssssouso)", method_list_units, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitsFiltered", SD_BUS_ARGS("as", states),
                                SD_BUS_RESULT("a(ssssssouso)", units),
                                method_list_units_filtered, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitsByPatterns", SD_BUS_ARGS("as", states, "as", patterns),
                                SD_BUS_RESULT("a(ssssssouso)", units),
                                method_list_units_by_patterns, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitsByNames", SD_BUS_ARGS("as", names),
                                SD_BUS_RESULT("a(ssssssouso)", units),
                                method_list_units_by_names, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("ListJobs", NULL, "a(usssoo)", method_list_jobs, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Subscribe", NULL, NULL, method_subscribe, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Unsubscribe", NULL, NULL, method_unsubscribe, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Reload", NULL, NULL, method_reload, 0),
        SD_BUS_METHOD("ListUnitFiles", NULL, "a(ss)", method_list_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitFilesByPatterns", SD_BUS_ARGS("as", states, "as", patterns),
                                SD_BUS_RESULT("a(ss)", unit_files),
                                method_list_unit_files_by_patterns, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("GetUnitFileState", SD_BUS_ARGS("s", file), SD_BUS_RESULT("s", state),
                                method_get_unit_file_state, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("GetUnitProcesses", SD_BUS_ARGS("s", name), SD_BUS_RESULT("a(sus)", processes),
                                method_get_unit_processes, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("StartTransientUnit",
                                SD_BUS_ARGS("s", name, "s", mode, "a(sv)", properties, "a(sa(sv))", aux),
                                SD_BUS_RESULT("o", job),
                                method_start_transient_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("SetEnvironment", SD_BUS_ARGS("as", assignments), SD_BUS_NO_RESULT,
                                method_set_environment, 0),
        SD_BUS_METHOD_WITH_ARGS("UnsetEnvironment", SD_BUS_ARGS("as", names), SD_BUS_NO_RESULT,
                                method_unset_environment, 0),
        SD_BUS_METHOD_WITH_ARGS("UnsetAndSetEnvironment",
                                SD_BUS_ARGS("as", names, "as", assignments), SD_BUS_NO_RESULT,
                                method_unset_and_set_environment, 0),
        /* dbus-broker forwards org.freedesktop.DBus.UpdateActivationEnvironment
         * here as SetActivationEnvironment(a{ss}) (launch/launcher.c);
         * upstream systemd does not export it, accepting it is a no-op. */
        SD_BUS_METHOD("SetActivationEnvironment", "a{ss}", NULL,
                      method_set_activation_environment, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("GetDefaultTarget", NULL, "s", method_get_default_target, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("RefUnit", "s", "", method_ref_unit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("UnrefUnit", "s", "", method_ref_unit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("SetUnitProperties", "sba(sv)", "", method_set_unit_properties, 0),
        SD_BUS_METHOD("LinkUnitFiles", "asbb", "a(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("RevertUnitFiles", "as", "a(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("PresetUnitFiles", "asbb", "ba(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("PresetUnitFilesWithMode", "assbb", "ba(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("MaskUnitFiles", "asbb", "a(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("UnmaskUnitFiles", "asb", "a(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("ReenableUnitFiles", "asbb", "ba(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("SetDefaultTarget", "sb", "a(sss)", method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("EnableUnitFiles",
                                SD_BUS_ARGS("as", files, "b", runtime, "b", force),
                                SD_BUS_RESULT("b", carries_install_info, "a(sss)", changes),
                                method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("DisableUnitFiles",
                                SD_BUS_ARGS("as", files, "b", runtime),
                                SD_BUS_RESULT("a(sss)", changes),
                                method_disable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("EnableUnitFilesWithFlags",
                                SD_BUS_ARGS("as", files, "t", flags),
                                SD_BUS_RESULT("b", carries_install_info, "a(sss)", changes),
                                method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("DisableUnitFilesWithFlags",
                                SD_BUS_ARGS("as", files, "t", flags),
                                SD_BUS_RESULT("a(sss)", changes),
                                method_disable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("DisableUnitFilesWithFlagsAndInstallInfo",
                                SD_BUS_ARGS("as", files, "t", flags),
                                SD_BUS_RESULT("b", carries_install_info, "a(sss)", changes),
                                method_disable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),

        SD_BUS_SIGNAL_WITH_ARGS("UnitNew", SD_BUS_ARGS("s", id, "o", unit), 0),
        SD_BUS_SIGNAL_WITH_ARGS("UnitRemoved", SD_BUS_ARGS("s", id, "o", unit), 0),
        SD_BUS_SIGNAL_WITH_ARGS("JobNew", SD_BUS_ARGS("u", id, "o", job, "s", unit), 0),
        SD_BUS_SIGNAL_WITH_ARGS("JobRemoved", SD_BUS_ARGS("u", id, "o", job, "s", unit, "s", result), 0),
        SD_BUS_SIGNAL_WITH_ARGS("StartupFinished",
                                SD_BUS_ARGS("t", firmware, "t", loader, "t", kernel, "t", initrd,
                                            "t", userspace, "t", total), 0),
        SD_BUS_SIGNAL("UnitFilesChanged", NULL, 0),
        SD_BUS_SIGNAL_WITH_ARGS("Reloading", SD_BUS_ARGS("b", active), 0),

        SD_BUS_PROPERTY("Version", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Features", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Virtualization", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("ConfidentialVirtualization", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Architecture", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Tainted", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("UserspaceTimestamp", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("UserspaceTimestampMonotonic", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("NNames", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("NFailedUnits", "u", mgr_prop_u, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("NJobs", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("NInstalledJobs", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("NFailedJobs", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("Progress", "d", mgr_prop_d, 0, 0),
        SD_BUS_PROPERTY("Environment", "as", mgr_prop_environment, 0, 0),
        SD_BUS_PROPERTY("ConfirmSpawn", "b", mgr_prop_b, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("ShowStatus", "b", mgr_prop_b, 0, 0),
        SD_BUS_PROPERTY("UnitPath", "as", mgr_prop_unit_path, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStandardOutput", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStandardError", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("ControlGroup", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("SystemState", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("ExitCode", "y", mgr_prop_y, 0, 0),
        SD_BUS_PROPERTY("DefaultTimerAccuracyUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTimeoutStartUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTimeoutStopUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTimeoutAbortUSec", "t", mgr_prop_t, 0, 0),
        SD_BUS_PROPERTY("DefaultRestartUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStartLimitIntervalUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStartLimitBurst", "u", mgr_prop_u, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTasksMax", "t", mgr_prop_t, 0, 0),
        SD_BUS_PROPERTY("DefaultMemoryPressureWatch", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("LogLevel", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("LogTarget", "s", mgr_prop_s, 0, 0),
        SD_BUS_VTABLE_END
};

const sd_bus_vtable bus_job_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("Cancel", NULL, NULL, job_method_cancel, 0),
        SD_BUS_PROPERTY("Id", "u", job_prop_id, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Unit", "(so)", job_prop_unit, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("JobType", "s", job_prop_type, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("State", "s", job_prop_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_VTABLE_END
};
