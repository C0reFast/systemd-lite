/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <fcntl.h>
#include <sys/inotify.h>
#include <unistd.h>

#include "alloc-util.h"
#include "dirent-util.h"
#include "fd-util.h"
#include "fs-util.h"
#include "glob-util.h"
#include "inotify-util.h"
#include "log.h"
#include "mkdir.h"
#include "path-util.h"
#include "stat-util.h"
#include "string-util.h"
#include "strv.h"
#include "unit-name.h"
#include "manager-internal.h"

/* --- path units -------------------------------------------------------------
 * Mirrors path_spec_watch()/path_spec_check_good() in src/core/path.c: watch
 * every existing parent directory so a not-yet-existing path can appear. */

static uint32_t path_flags(const char *kind) {
        if (streq(kind, "PathExists") || streq(kind, "PathExistsGlob"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB;
        if (streq(kind, "PathChanged"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB|IN_CLOSE_WRITE|IN_CREATE|IN_DELETE|IN_MOVED_FROM|IN_MOVED_TO;
        if (streq(kind, "PathModified"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB|IN_CLOSE_WRITE|IN_CREATE|IN_DELETE|IN_MOVED_FROM|IN_MOVED_TO|IN_MODIFY;
        if (streq(kind, "DirectoryNotEmpty"))
                return IN_DELETE_SELF|IN_MOVE_SELF|IN_ATTRIB|IN_CREATE|IN_MOVED_TO;
        return 0;
}

static bool path_spec_good(Unit *u _unused_, PathSpec *p, bool initial) {
        if (streq(p->kind, "PathExists"))
                return access(p->path, F_OK) >= 0;
        if (streq(p->kind, "PathExistsGlob"))
                return glob_exists(p->path) > 0;
        if (streq(p->kind, "DirectoryNotEmpty")) {
                int k = dir_is_empty_at(AT_FDCWD, p->path, /* ignore_hidden_or_backup= */ true);
                return k == 0;
        }
        if (streq(p->kind, "PathChanged") || streq(p->kind, "PathModified")) {
                bool exists = access(p->path, F_OK) >= 0;
                bool good = !initial && exists != p->previous_exists;
                p->previous_exists = exists;
                return good;
        }
        return false;
}

void path_disarm(Unit *u) {
        u->path_recheck = false;
        u->path_source = sd_event_source_disable_unref(u->path_source);
        u->path_inotify_fd = safe_close(u->path_inotify_fd);
}

static void path_trigger(Unit *u) {
        Unit *service = trigger_unit(u);
        Job *j;

        if (!service || service->load_state != UNIT_LOADED) {
                log_warning("%s: unit to trigger %s is not loadable.", u->name, strna(u->path_unit));
                return;
        }
        if (service->active_state != UNIT_ACTIVE && service->phase == PHASE_IDLE && !service->start_requested) {
                /* A oneshot can exit while its start job is still being completed.
                 * Recheck after dispatch instead of merging into that job. */
                if (service->job) {
                        path_disarm(u);
                        u->path_recheck = true;
                        unit_set_state(u, UNIT_ACTIVE, "running");
                        return;
                }
                if (!unit_trigger_allowed(u))
                        return;
                j = manager_enqueue_job(u->manager, service, JOB_START);
                if (j)
                        manager_queue_job(u->manager, j);
        }
        path_disarm(u);
        unit_set_state(u, UNIT_ACTIVE, "running");
}

static int path_dispatch_io(sd_event_source *s _unused_, int fd, uint32_t revents _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);
        union inotify_event_buffer buffer;
        ssize_t n;
        bool triggered = false, refresh = false;

        n = read(fd, &buffer, sizeof buffer);
        if (n < 0)
                return ERRNO_IS_TRANSIENT(errno) ? 0 : -errno;

        if (u->active_state != UNIT_ACTIVE || u->stop_requested)
                return 0;

        /* Any event on the watched tree: re-evaluate the specs. PathChanged
         * also fires on create/delete inside a watched directory. */
        for (PathSpec *p = u->paths; p; p = p->next) {
                if (path_spec_good(u, p, /* initial= */ false)) {
                        triggered = true;
                        break;
                }
                if (p->target_wd < 0)
                        refresh = true;
                if (STR_IN_SET(p->kind, "PathChanged", "PathModified"))
                        FOREACH_INOTIFY_EVENT(e, buffer, (size_t) n)
                                if (e->wd == p->target_wd && (e->mask & path_flags(p->kind))) {
                                        triggered = true;
                                        break;
                                }
        }
        FOREACH_INOTIFY_EVENT(e, buffer, (size_t) n)
                if (e->mask & (IN_DELETE_SELF|IN_MOVE_SELF|IN_IGNORED))
                        refresh = true;
        if (triggered)
                path_trigger(u);
        else if (refresh && path_arm(u) < 0)
                unit_mark_failed(u, "resources");
        return 0;
}

/* When a condition or dependency skips activation there may be no state
 * transition. Reinstall edge watches without immediately retrying a true
 * level condition. A new event (or reload) can try again. */
static int path_install_watches(Unit *u, bool check_level) {
        Manager *m = u->manager;
        int r;

        path_disarm(u);

        for (PathSpec *p = u->paths; p; p = p->next)
                if (path_spec_good(u, p, /* initial= */ true) && check_level) {
                        path_trigger(u);
                        if (u->active_state == UNIT_FAILED || streq_ptr(u->substate, "running"))
                                return 0;
                        check_level = false;
                }

        u->path_inotify_fd = inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
        if (u->path_inotify_fd < 0)
                return -errno;

        for (PathSpec *p = u->paths; p; p = p->next) {
                _cleanup_free_ char *copy = strdup(p->path);
                uint32_t flags = path_flags(p->kind);

                p->target_wd = -1;
                if (!copy)
                        return -ENOMEM;
                if (flags == 0) {
                        log_warning("%s: unsupported %s=, ignoring.", u->name, p->kind);
                        continue;
                }
                if (u->path_make_directory && streq(p->kind, "DirectoryNotEmpty"))
                        (void) mkdir_p(p->path, u->path_directory_mode);
                else if (u->path_make_directory && !STR_IN_SET(p->kind, "PathExists", "PathExistsGlob"))
                        (void) mkdir_parents(p->path, u->path_directory_mode);

                /* Watch the target plus every existing ancestor. */
                for (char *slash = strchr(copy, '/'); ; slash = strchr(slash + 1, '/')) {
                        uint32_t f = slash ? IN_MOVE_SELF|IN_DELETE_SELF|IN_CREATE|IN_MOVED_TO : flags;
                        char tmp = 0;
                        if (slash) {
                                char *cut = slash + (slash == copy);
                                tmp = *cut;
                                *cut = 0;
                                if (streq(p->kind, "PathExistsGlob") && string_is_glob(copy)) {
                                        _cleanup_globfree_ glob_t matches = {};
                                        r = safe_glob(copy, GLOB_ONLYDIR|GLOB_BRACE|GLOB_NOSORT, &matches);
                                        if (r == -ENOENT)
                                                break;
                                        if (r < 0)
                                                return r;
                                        STRV_FOREACH(dir, matches.gl_pathv)
                                                if (inotify_add_watch(u->path_inotify_fd, *dir, f|IN_MASK_ADD) < 0 &&
                                                    !IN_SET(errno, ENOENT, ENOTDIR))
                                                        return -errno;
                                } else if (inotify_add_watch(u->path_inotify_fd, copy, f|IN_MASK_ADD) < 0) {
                                        if (!IN_SET(errno, ENOENT, ENOTDIR))
                                                return -errno;
                                        break;
                                }
                                *cut = tmp;
                        } else {
                                p->target_wd = inotify_add_watch(u->path_inotify_fd, copy, f|IN_MASK_ADD);
                                if (p->target_wd < 0 && !IN_SET(errno, ENOENT, ENOTDIR))
                                        return -errno;
                                break;
                        }
                }
        }

        /* Close the check/watch race when several missing components appear
         * during setup and no further filesystem event follows. */
        for (PathSpec *p = u->paths; p; p = p->next)
                if (path_spec_good(u, p, false) && check_level) {
                        path_trigger(u);
                        return 0;
                }

        r = sd_event_add_io(m->event, &u->path_source, u->path_inotify_fd, EPOLLIN, path_dispatch_io, u);
        if (r < 0)
                return r;
        (void) sd_event_source_set_ratelimit(u->path_source, 2 * USEC_PER_SEC, 150);
        unit_set_state(u, UNIT_ACTIVE, "waiting");
        return 0;
}

int path_arm_full(Unit *u, bool check_level) {
        int r = path_install_watches(u, check_level);
        if (r < 0) {
                path_disarm(u);
                log_warning_errno(r, "%s: cannot install path watches: %m", u->name);
        }
        return r;
}

int path_arm(Unit *u) {
        return path_arm_full(u, true);
}
