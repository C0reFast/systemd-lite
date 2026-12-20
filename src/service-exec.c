/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sd-daemon.h"

#include "alloc-util.h"
#include "chase.h"
#include "env-file.h"
#include "env-util.h"
#include "exit-status.h"
#include "extract-word.h"
#include "fd-util.h"
#include "fileio.h"
#include "fs-util.h"
#include "hexdecoct.h"
#include "io-util.h"
#include "log.h"
#include "mkdir.h"
#include "parse-util.h"
#include "path-util.h"
#include "process-util.h"
#include "signal-util.h"
#include "string-util.h"
#include "strv.h"
#include "user-util-lite.h"
#include "user-util.h"
#include "manager-internal.h"

static int apply_supplementary_groups(Unit *u) {
        _cleanup_free_ gid_t *groups = NULL;
        size_t n = 0;

        if (!strv_isempty(u->supplementary_groups)) {
                groups = new(gid_t, strv_length(u->supplementary_groups));
                if (!groups)
                        return -ENOMEM;
        }
        STRV_FOREACH(name, u->supplementary_groups) {
                _cleanup_free_ struct group *gr = NULL;
                gid_t gid;

                if (parse_gid(*name, &gid) < 0) {
                        int r = lite_getgrnam(*name, &gr);
                        if (r < 0)
                                return r;
                        gid = gr->gr_gid;
                }
                groups[n++] = gid;
        }
        return maybe_setgroups(n, groups);
}

static int unit_exec_ready_handler(sd_event_source *s _unused_, int fd, uint32_t revents, void *userdata);

/* --- process supervision -------------------------------------------------- */

typedef struct DirectoryList {
        const char *root, *variable;
        char **names;
        mode_t mode;
} DirectoryList;

#define UNIT_DIRECTORIES(u) ((DirectoryList[]) {                                                \
        { (u)->manager->runtime_root, "RUNTIME_DIRECTORY", (u)->runtime_directories, (u)->runtime_directory_mode }, \
        { "/var/lib", "STATE_DIRECTORY", (u)->state_directories, (u)->state_directory_mode },     \
        { "/var/cache", "CACHE_DIRECTORY", (u)->cache_directories, (u)->cache_directory_mode },    \
        { "/var/log", "LOGS_DIRECTORY", (u)->logs_directories, (u)->logs_directory_mode },        \
        {} })

/* Store paths relative to the runtime root. Hex encoding keeps filenames out of the line grammar. */
static int remember_directory(Unit *u, int fd, const char *path) {
        const char *relative = path_startswith(path, u->manager->runtime_root);
        _cleanup_free_ char *encoded = NULL, *record = NULL;
        struct stat st;

        if (fstat(fd, &st) < 0)
                return -errno;
        if (isempty(relative))
                return -EINVAL;
        encoded = hexmem(relative, strlen(relative));
        if (!encoded || asprintf(&record, "%ju:%ju:%s", (uintmax_t) st.st_dev, (uintmax_t) st.st_ino, encoded) < 0)
                return -ENOMEM;
        return strv_prepend(&u->created_directories, record);
}

static int prepare_directory(Unit *u, DirectoryList *list, const char *name, uid_t uid, gid_t gid) {
        _cleanup_strv_free_ char **components = NULL;
        _cleanup_free_ char *path = NULL;
        _cleanup_close_ int parent = -EBADF;

        if (!path_is_normalized(name) || path_is_absolute(name) || strchr(name, ':'))
                return -EINVAL;
        components = strv_split(name, "/");
        path = strdup(list->root);
        if (!components || !path)
                return -ENOMEM;
        if (strv_isempty(components))
                return -EINVAL;
        parent = open(path, O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if (parent < 0)
                return -errno;
        STRV_FOREACH(part, components) {
                if (!filename_is_valid(*part))
                        return -EINVAL;
                if (!path_extend(&path, *part))
                        return -ENOMEM;
                bool created = mkdirat(parent, *part, part[1] ? 0755 : 0700) >= 0;
                if (!created && errno != EEXIST)
                        return -errno;
                _cleanup_close_ int fd = openat(parent, *part, O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
                if (fd < 0)
                        return -errno;
                if (created && list->names == u->runtime_directories) {
                        int r = remember_directory(u, fd, path);
                        if (r < 0) {
                                (void) unlinkat(parent, *part, AT_REMOVEDIR);
                                return r;
                        }
                }
                safe_close(parent);
                parent = TAKE_FD(fd);
        }
        if (fchown(parent, uid, gid) < 0 || fchmod(parent, list->mode) < 0)
                return -errno;
        return 0;
}

int unit_prepare_directories(Unit *u) {
        _cleanup_free_ struct passwd *pw = NULL;
        _cleanup_free_ struct group *gr = NULL;

        if (strv_isempty(u->runtime_directories) && strv_isempty(u->state_directories) &&
            strv_isempty(u->cache_directories) && strv_isempty(u->logs_directories))
                return 0;
        if ((u->user && lite_getpwnam(u->user, &pw) < 0) ||
            (u->group && lite_getgrnam(u->group, &gr) < 0))
                return -ESRCH;

        for (DirectoryList *list = UNIT_DIRECTORIES(u); list->root; list++)
                STRV_FOREACH(name, list->names) {
                        int r = prepare_directory(u, list, *name, pw ? pw->pw_uid : geteuid(),
                                                  gr ? gr->gr_gid : pw ? pw->pw_gid : getegid());
                        if (r < 0)
                                return r;
                }
        return 0;
}

void unit_release_directories(Unit *u) {
        if (u->preserve_runtime || (u->preserve_on_restart && u->restart_after_stop))
                return;
        STRV_FOREACH(record, u->created_directories) {
                _cleanup_free_ char *relative = NULL, *name = NULL, *path = NULL;
                uintmax_t device, inode;
                struct stat st;
                size_t size;
                int offset = 0;

                if (sscanf(*record, "%ju:%ju:%n", &device, &inode, &offset) != 2 || offset <= 0 ||
                    unhexmem(*record + offset, (void**) &relative, &size) < 0 ||
                    size == 0 || strlen(relative) != size || path_is_absolute(relative) ||
                    !path_is_normalized(relative))
                        continue;
                path = path_join(u->manager->runtime_root, relative);
                if (!path)
                        continue;
                _cleanup_close_ int parent = chase_and_open_parent(path, NULL, CHASE_PROHIBIT_SYMLINKS, &name);
                if (parent < 0 || fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) < 0 ||
                    !S_ISDIR(st.st_mode) || st.st_dev != device || st.st_ino != inode)
                        continue;
                if (unlinkat(parent, name, AT_REMOVEDIR) < 0 && !IN_SET(errno, ENOENT, ENOTEMPTY))
                        log_warning_errno(errno, "%s: cannot remove %s: %m", u->name, path);
        }
        u->created_directories = strv_free(u->created_directories);
}

static int unit_build_environment(Unit *u, char ***ret) {
        _cleanup_strv_free_ char **env = NULL;

        for (DirectoryList *list = UNIT_DIRECTORIES(u); list->root; list++) {
                _cleanup_strv_free_ char **paths = NULL;
                if (strv_isempty(list->names))
                        continue;
                STRV_FOREACH(name, list->names)
                        if (strv_extendf(&paths, "%s/%s", list->root, *name) < 0)
                                return -ENOMEM;
                _cleanup_free_ char *joined = strv_join(paths, ":");
                if (!joined || strv_env_assign(&env, list->variable, joined) < 0)
                        return -ENOMEM;
        }
        STRV_FOREACH(name, u->pass_environment) {
                const char *v = secure_getenv(*name);
                if (v && strv_extendf(&env, "%s=%s", *name, v) < 0)
                        return -ENOMEM;
        }
        char **configured = strv_env_merge(env, u->manager->environment, u->environment);
        if (!configured)
                return -ENOMEM;
        strv_free(env);
        env = configured;
        STRV_FOREACH(fn, u->environment_files) {
                _cleanup_strv_free_ char **file_env = NULL;
                const char *path = *fn;
                bool optional = path[0] == '-';
                int r;

                if (optional)
                        path++;
                r = load_env_file(NULL, path, &file_env);
                if (r < 0 && !optional)
                        return log_error_errno(r, "%s: cannot read EnvironmentFile %s: %m", u->name, path);
                STRV_FOREACH(e, file_env)
                        if (strv_env_replace_strdup(&env, *e) < 0)
                                return -ENOMEM;
        }

        /* systemd.exec(5) "Environment Variables Set or Propagated by the
         * Service Manager": identity variables are generated from the passwd
         * entry of the user the process runs as (User=, else the manager's
         * euid), but the manager's own environment block takes precedence
         * over generated values (source order in systemd.exec(5)), and unit
         * Environment=/EnvironmentFile= assignments take precedence over
         * both. */
        /* /etc/passwd only: glibc getpwnam/getpwuid (also the _r variants)
         * dlopen NSS modules, which a static binary must not do; distro
         * nsswitch lists sss, whose module is absent in minimal images and
         * crashes glibc with SIGFPE. */
        _cleanup_free_ struct passwd *pw_storage = NULL;
        struct passwd *pw = NULL;
        if (u->user)
                (void) lite_getpwnam(u->user, &pw_storage);
        else
                (void) lite_getpwuid(geteuid(), &pw_storage);
        pw = pw_storage;
        if (u->user && !pw)
                log_warning("Cannot resolve passwd entry for user '%s', not setting $USER/$LOGNAME/$HOME/$SHELL.", u->user);
        if (pw) {
                /* With User= the generated identity describes the target
                 * user and wins over the manager's inherited environment;
                 * without User= the inherited value (if any) wins. */
                if ((pw->pw_name && !strv_env_get(env, "USER") &&
                     (u->manager->strict_environment || u->user || !secure_getenv("USER")) &&
                     strv_extendf(&env, "USER=%s", pw->pw_name) < 0) ||
                    (pw->pw_name && !strv_env_get(env, "LOGNAME") &&
                     (u->manager->strict_environment || u->user || !secure_getenv("LOGNAME")) &&
                     strv_extendf(&env, "LOGNAME=%s", pw->pw_name) < 0) ||
                    (pw->pw_dir && !strv_env_get(env, "HOME") &&
                     (u->manager->strict_environment || u->user || !secure_getenv("HOME")) &&
                     strv_extendf(&env, "HOME=%s", pw->pw_dir) < 0) ||
                    (pw->pw_shell && !strv_env_get(env, "SHELL") &&
                     (u->manager->strict_environment || u->user || !secure_getenv("SHELL")) &&
                     strv_extendf(&env, "SHELL=%s", pw->pw_shell) < 0))
                        return -ENOMEM;
        }
        if (u->manager->user_mode) {
                if (!strv_env_get(env, "XDG_RUNTIME_DIR")) {
                        const char *xrd = secure_getenv("XDG_RUNTIME_DIR");
                        if (xrd && strv_extendf(&env, "XDG_RUNTIME_DIR=%s", xrd) < 0)
                                return -ENOMEM;
                }
                /* The user manager's session bus address, so clients inside
                 * the service (and shells it spawns) reach the right bus. */
                if (!strv_env_get(env, "DBUS_SESSION_BUS_ADDRESS")) {
                        const char *xrd = secure_getenv("XDG_RUNTIME_DIR");
                        _cleanup_free_ char *address = NULL;
                        if (xrd) {
                                address = path_join(xrd, "bus");
                                if (!address)
                                        return -ENOMEM;
                                if (strv_extendf(&env, "DBUS_SESSION_BUS_ADDRESS=unix:path=%s", address) < 0)
                                        return -ENOMEM;
                        }
                }
        }

        /* systemd.exec(5): assignments keep $VAR literal; expansion happens
         * only on Exec* command lines (replace_env_argv at spawn). */
        if (!env) {
                env = new0(char*, 1);
                if (!env)
                        return -ENOMEM;
        }
        *ret = TAKE_PTR(env);
        return 0;
}

int unit_child_handler(sd_event_source *s, const siginfo_t *si, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (s == u->main_child_source)
                u->main_child_source = sd_event_source_disable_unref(u->main_child_source);
        else if (s == u->child_source)
                u->child_source = sd_event_source_disable_unref(u->child_source);
        else {
                sd_event_source_disable_unref(s);
                if (si->si_pid != u->main_pid && si->si_pid != u->running_pid)
                        return 0;
        }
        unit_child_exited(u, si->si_pid, si->si_code, si->si_status);
        return 0;
}

static void child_fail(int fd, int status) {
        uint8_t b = 0;
        if (fd >= 0)
                (void) loop_write(fd, &b, sizeof b);
        _exit(status);
}

int unit_spawn(Unit *u, Command *command, CommandPhase phase, bool main_process) {
        _cleanup_strv_free_ char **env = NULL, **argv = NULL;
        _cleanup_free_ char *executable = NULL;
        _cleanup_free_ int *except_fds = NULL;
        _cleanup_strv_free_ char **socket_names = NULL;
        size_t n_socket_fds = 0;
        int exec_pair[2] = EBADF_PAIR, r;
        pid_t pid;

        assert(command);
        assert(command->argv && command->argv[0]);

        bool simple_start = main_process && u->service_kind == SERVICE_SIMPLE;
        bool exec_start = main_process && u->service_kind == SERVICE_EXEC;
        bool lookup_in_child = simple_start || exec_start || command->ignore_failure;

        if (!lookup_in_child) {
                r = find_executable_full(command->path, NULL, u->exec_search_path, true, &executable, NULL);
                if (r < 0) {
                        log_error_errno(r, "%s: cannot find executable %s: %m", u->name, command->path);
                        return r;
                }
        }

        r = unit_build_environment(u, &env);
        if (r < 0)
                return r;

        if (socketpair(AF_UNIX, SOCK_STREAM|SOCK_CLOEXEC, 0, exec_pair) < 0)
                return -errno;
        if (exec_start) {
                r = fd_nonblock(exec_pair[0], true);
                if (r < 0) {
                        safe_close_pair(exec_pair);
                        return r;
                }
        }

        if (main_process && phase == PHASE_START && u->type == UNIT_SERVICE) {
                r = unit_collect_socket_fds(u, &except_fds, &socket_names, &n_socket_fds);
                if (r < 0) {
                        safe_close_pair(exec_pair);
                        return r;
                }
        }

        /* Mirror upstream exec-invoke: the child keeps only stdio, the
         * listening fds and the exec status socket; everything else the
         * manager holds must not leak into the service. Listening fds come
         * first so FORK_PACK_FDS places them at SD_LISTEN_FDS_START; the
         * exec socket follows and keeps CLOEXEC so its closure signals
         * execve() success to the manager. */
        if (!GREEDY_REALLOC(except_fds, n_socket_fds + 1)) {
                safe_close_pair(exec_pair);
                return -ENOMEM;
        }
        except_fds[n_socket_fds] = exec_pair[1];
        /* StandardInput/Output/ErrorFileDescriptor: connect the client's
         * descriptors to the child's stdio (exec-invoke setup_input/output).
         * rearrange_stdio() consumes them, so they must not be packed. */
        int stdio_fds[3] = { u->stdin_fd, u->stdout_fd, u->stderr_fd };
        bool have_stdio_fds = u->stdin_fd >= 0 || u->stdout_fd >= 0 || u->stderr_fd >= 0;
        ForkFlags fork_flags = FORK_RESET_SIGNALS|FORK_CLOSE_ALL_FDS|FORK_PACK_FDS;
        if (have_stdio_fds)
                fork_flags |= FORK_REARRANGE_STDIO;
        r = safe_fork_full(u->name, have_stdio_fds ? stdio_fds : NULL, except_fds, n_socket_fds + 1,
                           fork_flags, &pid);
        if (r < 0) {
                safe_close_pair(exec_pair);
                return r;
        }
        if (r == 0) {
                /* Child. */
                _cleanup_strv_free_ char **merged = NULL;
                size_t n_listen = n_socket_fds;
                /* pack_fds() rewrote except_fds[] in place with the new
                 * numbers; the exec write end is not necessarily
                 * SD_LISTEN_FDS_START+n_listen if a target slot was busy. */
                int exec_write_fd = except_fds[n_listen];

                /* Wait for both event sources before running any service code. EOF means
                 * that the manager could not register us or died during setup. */
                uint8_t start;
                if (loop_read(exec_write_fd, &start, sizeof start, false) != sizeof start || start != 1)
                        _exit(EXIT_FAILURE);

                /* exec-invoke.c: unless SameProcessGroup=yes the service gets
                 * its own session/process group, so KillMode=control-group /
                 * mixed can signal the whole group with kill(-pid). */
                if (!u->same_pgrp && setsid() < 0)
                        child_fail(exec_write_fd, EXIT_SETSID);

                /* F_DUPFD in pack_fds() does not carry O_CLOEXEC over to the
                 * new descriptor; restore it so execve() closes the write
                 * end and the parent sees EOF (upstream exec-invoke keeps
                 * exec_fd CLOEXEC for exactly this reason). */
                if (fd_cloexec(exec_write_fd, true) < 0)
                        child_fail(exec_write_fd, EXIT_FDS);

                /* exec_pair[0] was already closed by FORK_CLOSE_ALL_FDS. */
                /* Listening fds must survive execve(); the exec socket must not. */
                for (size_t i = 0; i < n_listen; i++) {
                        if (fd_cloexec(except_fds[i], false) < 0)
                                child_fail(exec_write_fd, EXIT_FDS);
                        /* Upstream flag_fds(): passed sockets are blocking
                         * unless NonBlocking=yes (not supported here). */
                        if (fd_nonblock(except_fds[i], false) < 0)
                                child_fail(exec_write_fd, EXIT_FDS);
                }

                /* Resolve credentials before chdir: WorkingDirectory=~ is
                 * the home of the user the process will run as, taken from
                 * passwd (systemd.exec(5)), never from the manager's own
                 * inherited $HOME. */
                _cleanup_free_ struct passwd *pw = NULL;
                if (u->manager->raised_nofile && !u->limits[RLIMIT_NOFILE] &&
                    setrlimit(RLIMIT_NOFILE, &u->manager->inherited_nofile) < 0)
                        child_fail(exec_write_fd, EXIT_LIMITS);
                if (u->type == UNIT_SERVICE) {
                        umask(u->file_creation_mask);
                        if (u->nice_level != INT_MAX && setpriority(PRIO_PROCESS, 0, u->nice_level) < 0)
                                child_fail(exec_write_fd, EXIT_NICE);
                        if (setrlimit_closest_all((const struct rlimit *const*) u->limits, NULL) < 0)
                                child_fail(exec_write_fd, EXIT_LIMITS);
                }
                if (u->user || u->group || !strv_isempty(u->supplementary_groups)) {
                        gid_t gid = getgid();
                        uid_t uid = getuid();
                        if (u->group) {
                                _cleanup_free_ struct group *gr = NULL;
                                (void) lite_getgrnam(u->group, &gr);
                                if (!gr)
                                        child_fail(exec_write_fd, EXIT_GROUP);
                                gid = gr->gr_gid;
                        }
                        if (u->user) {
                                (void) lite_getpwnam(u->user, &pw);
                                if (!pw)
                                        child_fail(exec_write_fd, EXIT_USER);
                                uid = pw->pw_uid;
                                if (!u->group)
                                        gid = pw->pw_gid;
                        }
                        if (apply_supplementary_groups(u) < 0 || setgid(gid) < 0)
                                child_fail(exec_write_fd, EXIT_GROUP);
                        if (setuid(uid) < 0)
                                child_fail(exec_write_fd, EXIT_USER);
                }

                if (u->working_directory) {
                        const char *wd = u->working_directory;
                        if (streq(wd, "~")) {
                                if (!pw)
                                        (void) lite_getpwuid(geteuid(), &pw);
                                wd = pw && !isempty(pw->pw_dir) ? pw->pw_dir : "/";
                        }
                        if (chdir(wd) < 0 && !(u->working_directory_missing_ok && IN_SET(errno, ENOENT, EACCES)))
                                child_fail(exec_write_fd, EXIT_CHDIR);
                }

                static const int stdio_status[] = { EXIT_STDIN, EXIT_STDOUT, EXIT_STDERR };
                const char *stdio[] = { u->standard_input, u->standard_output, u->standard_error };
                for (int i = 0; i < 3; i++) {
                        const char *setting = stdio[i];
                        _cleanup_close_ int file = -EBADF;
                        int source;

                        if (!setting)
                                continue;
                        if (streq(setting, "socket")) {
                                if (n_listen != 1)
                                        child_fail(exec_write_fd, stdio_status[i]);
                                source = except_fds[0];
                        } else {
                                const char *path = streq(setting, "null") ? "/dev/null" : strchr(setting, ':') + 1;
                                int flags = i == 0 ? O_RDONLY : O_CREAT|O_WRONLY;
                                if (startswith(setting, "append:"))
                                        flags |= O_APPEND;
                                if (startswith(setting, "truncate:"))
                                        flags |= O_TRUNC;
                                source = file = open(path, flags|O_CLOEXEC|O_NOFOLLOW, 0644);
                        }
                        if (source < 0 || dup2(source, i) < 0)
                                child_fail(exec_write_fd, stdio_status[i]);
                }
                if (n_listen == 1 && (streq_ptr(u->standard_input, "socket") ||
                                      streq_ptr(u->standard_output, "socket") ||
                                      streq_ptr(u->standard_error, "socket"))) {
                        safe_close(except_fds[0]);
                        n_listen = 0;
                }

                /* Container defaults have lower priority than manager and unit settings. */
                merged = u->manager->strict_environment ? TAKE_PTR(env) : strv_env_merge(environ, env);
                if (!merged ||
                    (!strv_env_get(merged, "PATH") &&
                     strv_env_assign(&merged, "PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin") < 0) ||
                    strv_env_assign(&merged, "INVOCATION_ID", SD_ID128_TO_STRING(u->invocation_id)) < 0 ||
                    strv_env_assignf(&merged, "SYSTEMD_EXEC_PID", PID_FMT, getpid_cached()) < 0 ||
                    (u->manager->user_mode && strv_env_assignf(&merged, "MANAGERPID", PID_FMT, getppid()) < 0) ||
                    (u->main_pid > 0 && strv_env_assignf(&merged, "MAINPID", PID_FMT, u->main_pid) < 0))
                        child_fail(exec_write_fd, EXIT_MEMORY);
                if (phase == PHASE_STOP_POST) {
                        if (strv_env_assign(&merged, "SERVICE_RESULT", u->result ?: "success") < 0)
                                child_fail(exec_write_fd, EXIT_MEMORY);
                        if (u->exit_code == CLD_EXITED) {
                                if (strv_env_assign(&merged, "EXIT_CODE", "exited") < 0 ||
                                    strv_env_assignf(&merged, "EXIT_STATUS", "%d", u->exit_status) < 0)
                                        child_fail(exec_write_fd, EXIT_MEMORY);
                        } else if (IN_SET(u->exit_code, CLD_KILLED, CLD_DUMPED) &&
                                   (strv_env_assign(&merged, "EXIT_CODE", u->exit_code == CLD_DUMPED ? "dumped" : "killed") < 0 ||
                                    strv_env_assign(&merged, "EXIT_STATUS", signal_to_string(u->exit_status)) < 0))
                                child_fail(exec_write_fd, EXIT_MEMORY);
                }

                if (u->type == UNIT_SERVICE && (main_process || IN_SET(u->notify_access, NOTIFY_EXEC, NOTIFY_ALL))) {
                        _cleanup_free_ char *notify_path = path_join(u->manager->runtime_root, "systemd/notify");
                        if (!notify_path || strv_env_assign(&merged, "NOTIFY_SOCKET", notify_path) < 0)
                                child_fail(exec_write_fd, EXIT_MEMORY);
                }

                if (main_process && u->watchdog_usec > 0 && u->watchdog_usec != USEC_INFINITY &&
                    (strv_env_assignf(&merged, "WATCHDOG_USEC", "%" PRIu64, u->watchdog_usec) < 0 ||
                     strv_env_assignf(&merged, "WATCHDOG_PID", PID_FMT, getpid_cached()) < 0))
                        child_fail(exec_write_fd, EXIT_MEMORY);

                if (n_listen > 0) {
                        _cleanup_free_ char *names = strv_join(socket_names, ":");
                        if (!names || strv_env_assignf(&merged, "LISTEN_PID", PID_FMT, getpid_cached()) < 0 ||
                            strv_env_assignf(&merged, "LISTEN_FDS", "%zu", n_listen) < 0 ||
                            strv_env_assign(&merged, "LISTEN_FDNAMES", names) < 0)
                                child_fail(exec_write_fd, EXIT_MEMORY);
                }

                STRV_FOREACH(name, u->unset_environment)
                        strv_env_unset(merged, *name);

                if (lookup_in_child &&
                    find_executable_full(command->path, NULL, u->exec_search_path, true, &executable, NULL) < 0)
                        child_fail(exec_write_fd, EXIT_EXEC);

                if (exec_start) {
                        const uint8_t marker = 1;
                        if (loop_write(exec_write_fd, &marker, sizeof marker) < 0)
                                child_fail(exec_write_fd, EXIT_FDS);
                }
                if (!command->no_env_expand &&
                    replace_env_argv(command->argv, merged, &argv, NULL, NULL) < 0)
                        child_fail(exec_write_fd, EXIT_MEMORY);

                execve(executable, argv ?: command->argv, merged);
                child_fail(exec_write_fd, EXIT_EXEC);
        }

        safe_close(exec_pair[1]);
        _cleanup_(sd_event_source_unrefp) sd_event_source *child_source = NULL, *exec_source = NULL;

        r = sd_event_add_child(u->manager->event, &child_source, pid, WEXITED, unit_child_handler, u);
        if (r < 0)
                goto rollback;
        if (!simple_start) {
                r = sd_event_add_io(u->manager->event, &exec_source, exec_pair[0], EPOLLIN|EPOLLHUP,
                                    unit_exec_ready_handler, u);
                if (r < 0)
                        goto rollback;
                if (exec_start) {
                        r = sd_event_source_set_priority(exec_source, SD_EVENT_PRIORITY_NORMAL - 1);
                        if (r < 0)
                                goto rollback;
                }
        }
        if (send(exec_pair[0], &(uint8_t) { 1 }, 1, MSG_NOSIGNAL) < 0) {
                r = -errno;
                goto rollback;
        }

        if (main_process)
                u->connection_fd = safe_close(u->connection_fd);

        if (!main_process && u->main_pid > 0 && u->running_pid == u->main_pid && u->child_source) {
                /* A control command has its own watcher. Keep the main
                 * child registered even after that command has exited. */
                u->main_child_source = TAKE_PTR(u->child_source);
                u->main_exec_fd = TAKE_FD(u->exec_fd);
                u->exec_source = sd_event_source_disable_unref(u->exec_source);
        }

        command->pid = pid;
        dual_timestamp_now(&command->started);
        command->exited = (dual_timestamp) {};
        command->code = command->status = 0;
        u->running_command = command;
        u->running_phase = phase;
        u->running_pid = pid;
        if (main_process) {
                if (phase == PHASE_START)
                        u->main_ignore_failure = command->ignore_failure;
                u->exec_main_pid = pid;
                unit_set_pid(u, &u->main_pid, pid);
                u->exit_timestamp = u->exit_timestamp_monotonic = 0;
                u->exit_code = u->exit_status = 0;
                u->main_pid_external = false;
                u->main_pid_starttime = pid_starttime(pid);
                u->main_pgid = u->same_pgrp ? 0 : pid;
                u->start_timestamp = now(CLOCK_REALTIME);
                u->start_timestamp_monotonic = now(CLOCK_MONOTONIC);
                /* Type=dbus: readiness is the bus name appearing, not the
                 * exec itself; watch it from spawn so a fast owner is not
                 * missed. */
                if (phase == PHASE_START && u->service_kind == SERVICE_DBUS)
                        (void) bus_unit_watch_name(u);
        } else {
                unit_set_pid(u, &u->control_pid, pid);
                u->control_starttime = pid_starttime(pid);
        }

        u->child_source = TAKE_PTR(child_source);
        u->exec_source = TAKE_PTR(exec_source);
        u->exec_fd = exec_pair[0];
        u->exec_handoff = false;
        (void) unit_save_state(u);
        return 0;

rollback:
        exec_source = sd_event_source_disable_unref(exec_source);
        child_source = sd_event_source_disable_unref(child_source);
        safe_close(exec_pair[0]);
        (void) kill(pid, SIGKILL);
        (void) wait_for_terminate(pid, NULL);
        return log_error_errno(r, "%s: Failed to register child: %m", u->name);
}

static int unit_exec_ready_handler(sd_event_source *s _unused_, int fd, uint32_t revents _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (u->running_pid <= 0)
                return 0;

        if (u->running_phase == PHASE_START && u->service_kind == SERVICE_EXEC) {
                /* As in upstream service_dispatch_exec_io(), EOF only
                 * confirms exec after the child announces the handoff.
                 * Setup failure or a failed execve() writes a zero byte. */
                for (;;) {
                        uint8_t marker;
                        ssize_t n = read(fd, &marker, sizeof marker);

                        if (n < 0) {
                                if (errno == EINTR)
                                        continue;
                                return errno == EAGAIN ? 0 : -errno;
                        }
                        if (n == 0)
                                break;
                        u->exec_handoff = marker != 0;
                }
                u->exec_source = sd_event_source_disable_unref(u->exec_source);
                if (u->exec_handoff) {
                        u->exec_fd = safe_close(u->exec_fd);
                        unit_exec_ready(u, u->running_pid);
                }
                return 0;
        }

        u->exec_source = sd_event_source_disable_unref(u->exec_source);
        /* Stream sockets also report EPOLLIN on EOF. Leave a failure marker for SIGCHLD. */
        uint8_t marker;
        if (recv(fd, &marker, sizeof marker, MSG_PEEK|MSG_DONTWAIT) == 0) {
                u->exec_fd = safe_close(u->exec_fd);
                unit_exec_ready(u, u->running_pid);
        }
        return 0;
}
