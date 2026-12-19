/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include "dbus-internal.h"
#include "string-util.h"
#include "strv.h"

int service_prop_execution(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);

        if (streq(property, "SupplementaryGroups"))
                return append_strv(reply, u->supplementary_groups);
        if (streq(property, "UMask"))
                return sd_bus_message_append(reply, "u", (uint32_t) u->file_creation_mask);
        if (streq(property, "Nice"))
                return sd_bus_message_append(reply, "i", u->nice_level == INT_MAX ? getpriority(PRIO_PROCESS, 0) : u->nice_level);
        if (startswith(property, "Limit")) {
                int resource = startswith(property, "LimitNOFILE") ? RLIMIT_NOFILE :
                               startswith(property, "LimitCORE") ? RLIMIT_CORE : RLIMIT_NPROC;
                struct rlimit limit;

                if (u->limits[resource])
                        limit = *u->limits[resource];
                else if (resource == RLIMIT_NOFILE && u->manager->raised_nofile)
                        limit = u->manager->inherited_nofile;
                else if (getrlimit(resource, &limit) < 0)
                        return -errno;
                return sd_bus_message_append(reply, "t", (uint64_t) (endswith(property, "Soft") ? limit.rlim_cur : limit.rlim_max));
        }
        if (streq(property, "StateDirectory"))
                return append_strv(reply, u->state_directories);
        if (streq(property, "StateDirectoryMode"))
                return sd_bus_message_append(reply, "u", (uint32_t) u->state_directory_mode);
        if (streq(property, "CacheDirectory"))
                return append_strv(reply, u->cache_directories);
        if (streq(property, "CacheDirectoryMode"))
                return sd_bus_message_append(reply, "u", (uint32_t) u->cache_directory_mode);
        if (streq(property, "LogsDirectory"))
                return append_strv(reply, u->logs_directories);
        if (streq(property, "LogsDirectoryMode"))
                return sd_bus_message_append(reply, "u", (uint32_t) u->logs_directory_mode);
        if (streq(property, "RuntimeDirectoryPreserve"))
                return sd_bus_message_append(reply, "s", u->preserve_runtime ? "yes" : u->preserve_on_restart ? "restart" : "no");
        if (streq(property, "RuntimeDirectory"))
                return append_strv(reply, u->runtime_directories);
        if (streq(property, "RuntimeDirectoryMode"))
                return sd_bus_message_append(reply, "u", (uint32_t) u->runtime_directory_mode);

        const char *setting = streq(property, "StandardInput") ? u->standard_input :
                              streq(property, "StandardOutput") ? u->standard_output : u->standard_error;
        if (!setting)
                return sd_bus_message_append(reply, "s", "inherit");
        if (startswith(setting, "append:"))
                return sd_bus_message_append(reply, "s", "append");
        if (startswith(setting, "truncate:"))
                return sd_bus_message_append(reply, "s", "truncate");
        return sd_bus_message_append(reply, "s", startswith(setting, "file:") ? "file" : setting);
}

int unit_prop_exit_status_set(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        int r;

        r = sd_bus_message_open_container(reply, 'r', "aiai");
        if (r < 0)
                return r;
        Unit *u = ASSERT_PTR(userdata);
        ExitFilter *filter = streq(property, "SuccessExitStatus") ? &u->success_exit :
                             streq(property, "RestartPreventExitStatus") ? &u->prevent_exit : &u->force_exit;
        for (int i = 0; i < 2; i++) {
                const bool *values = i == 0 ? filter->status : filter->signal;
                r = sd_bus_message_open_container(reply, 'a', "i");
                if (r < 0)
                        return r;
                for (int j = 0; j < (i == 0 ? 256 : NSIG); j++)
                        if (values[j]) {
                                r = sd_bus_message_append(reply, "i", j);
                                if (r < 0)
                                        return r;
                        }
                r = sd_bus_message_close_container(reply);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

int unit_prop_environment(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return append_strv(reply, u->environment);
}

int unit_prop_environment_files(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(sb)");
        if (r < 0)
                return r;
        STRV_FOREACH(fn, u->environment_files) {
                const char *p = *fn;
                bool optional = p[0] == '-';
                if (optional)
                        p++;
                r = sd_bus_message_append(reply, "(sb)", p, optional);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

int unit_prop_exec(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        CommandPhase phase = exec_phase_from_property(property);
        bool ex = endswith(property, "Ex");
        int r;

        r = sd_bus_message_open_container(reply, 'a', ex ? "(sasasttttuii)" : "(sasbttttuii)");
        if (r < 0)
                return r;
        if (phase >= 0)
                for (Command *c = u->commands[phase]; c; c = c->next) {
                        r = sd_bus_message_open_container(reply, 'r', ex ? "sasasttttuii" : "sasbttttuii");
                        if (r < 0)
                                return r;
                        r = sd_bus_message_append(reply, "s", c->path);
                        if (r < 0)
                                return r;
                        r = append_strv(reply, c->argv);
                        if (r < 0)
                                return r;
                        if (ex) {
                                _cleanup_strv_free_ char **flags = NULL;
                                if (c->ignore_failure && strv_extend(&flags, "ignore-failure") < 0)
                                        return -ENOMEM;
                                if (c->no_env_expand && strv_extend(&flags, "no-env-expand") < 0)
                                        return -ENOMEM;
                                r = append_strv(reply, flags);
                        } else
                                r = sd_bus_message_append(reply, "b", c->ignore_failure);
                        if (r < 0)
                                return r;
                        r = sd_bus_message_append(reply, "ttttuii",
                                                  c->started.realtime, c->started.monotonic,
                                                  c->exited.realtime, c->exited.monotonic,
                                                  (uint32_t) c->pid, c->code, c->status);
                        if (r < 0)
                                return r;
                        r = sd_bus_message_close_container(reply);
                        if (r < 0)
                                return r;
                }
        return sd_bus_message_close_container(reply);
}
