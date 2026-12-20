/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "alloc-util.h"
#include "fileio.h"
#include "fs-util.h"
#include "log.h"
#include "mkdir.h"
#include "path-util.h"
#include "random-util.h"
#include "siphash24.h"
#include "stat-util.h"
#include "string-util.h"
#include "unit-name.h"
#include "manager-internal.h"

/* --- timer units ------------------------------------------------------------
 * Follows timer_enter_waiting() in the pinned src/core/timer.c: monotonic
 * values are based on activation/startup (OnBootSec counts from manager
 * first startup in a container), OnUnitActive/InactiveSec on the trigger's
 * timestamps, OnCalendar via the vendored calendarspec parser. */

Unit* trigger_unit(Unit *u) {
        const char *name = u->type == UNIT_TIMER ? u->timer_unit : u->path_unit;
        if (!name)
                return NULL;
        return manager_load_unit(u->manager, name);
}

void trigger_service_notify(Unit *service) {
        if (!service || !service->manager || service->manager->shutting_down)
                return;
        for (Unit *u = service->manager->units; u; u = u->next) {
                if (!IN_SET(u->type, UNIT_TIMER, UNIT_PATH) || u->active_state != UNIT_ACTIVE)
                        continue;
                const char *name = u->type == UNIT_TIMER ? u->timer_unit : u->path_unit;
                if (!name || manager_get_unit(u->manager, name) != service)
                        continue;
                if (u->type == UNIT_TIMER && service->active_state == UNIT_ACTIVATING) {
                        for (TimerSpec *t = u->timers; t; t = t->next)
                                if (STR_IN_SET(t->kind, "OnUnitActiveSec", "OnUnitInactiveSec")) {
                                        (void) timer_arm(u);
                                        break;
                                }
                } else if (service->active_state == UNIT_ACTIVE && service->phase == PHASE_IDLE) {
                        if (u->type == UNIT_PATH) {
                                path_disarm(u);
                                unit_set_state(u, UNIT_ACTIVE, "running");
                        }
                } else if (IN_SET(service->active_state, UNIT_INACTIVE, UNIT_FAILED) &&
                           service->phase == PHASE_IDLE && !service->start_requested &&
                           !service->stop_requested) {
                        if (u->type == UNIT_TIMER) {
                                /* Other one-shot deadlines can pass while the busy
                                 * target has suspended the event sources. */
                                if (streq_ptr(u->substate, "running"))
                                        timer_consume_elapsed(u);
                                (void) timer_arm(u);
                        } else {
                                unit_set_state(u, UNIT_ACTIVE, "waiting");
                                if (path_arm(u) < 0)
                                        unit_mark_failed(u, "resources");
                        }
                }
        }
}

void timer_consume_elapsed(Unit *u) {
        usec_t timestamp = now(CLOCK_MONOTONIC);
        for (TimerSpec *t = u->timers; t; t = t->next)
                if (STR_IN_SET(t->kind, "OnActiveSec", "OnBootSec", "OnStartupSec") &&
                    t->elapse > 0 && t->elapse <= timestamp)
                        t->disabled = true;
}

static void timer_trigger(Unit *u) {
        Unit *service = trigger_unit(u);
        Job *j;

        timer_consume_elapsed(u);
        if (!service || service->load_state != UNIT_LOADED) {
                timer_disarm(u);
                unit_mark_failed(u, "resources");
                return;
        }
        if (service->active_state == UNIT_ACTIVE || service->phase != PHASE_IDLE || service->start_requested) {
                timer_disarm(u);
                unit_set_state(u, UNIT_ACTIVE, "running");
                return;
        }

        u->last_trigger_real = now(CLOCK_REALTIME);
        u->last_trigger_monotonic = now(CLOCK_MONOTONIC);
        if (u->timer_stamp_path)
                (void) touch_file(u->timer_stamp_path, true, u->last_trigger_real,
                                  UID_INVALID, GID_INVALID, MODE_INVALID);
        if (service->active_state != UNIT_ACTIVE && service->phase == PHASE_IDLE && !service->start_requested) {
                j = manager_enqueue_job(u->manager, service, JOB_START);
                if (j)
                        manager_queue_job(u->manager, j);
        }
        (void) timer_arm(u);
        /* Multiple rules can leave the timer waiting across a trigger. */
        (void) unit_save_state(u);
}

static int timer_elapsed_handler(sd_event_source *s, uint64_t usec _unused_, void *userdata) {
        Unit *u = ASSERT_PTR(userdata);

        if (s == u->timer_source_real)
                u->timer_source_real = sd_event_source_disable_unref(u->timer_source_real);
        else
                u->timer_source_monotonic = sd_event_source_disable_unref(u->timer_source_monotonic);
        if (u->active_state != UNIT_ACTIVE || u->stop_requested)
                return 0;
        timer_trigger(u);
        return 0;
}

void timer_disarm(Unit *u) {
        u->timer_source_real = sd_event_source_disable_unref(u->timer_source_real);
        u->timer_source_monotonic = sd_event_source_disable_unref(u->timer_source_monotonic);
        u->next_elapse_real = 0;
        u->next_elapse_monotonic = 0;
}

int timer_arm(Unit *u) {
        Manager *m = u->manager;
        usec_t now_mono = now(CLOCK_MONOTONIC), now_rt = now(CLOCK_REALTIME);
        usec_t next_mono = USEC_INFINITY, next_rt = USEC_INFINITY;
        bool waiting_for_unit = false;
        Unit *service = trigger_unit(u);
        int r;

        timer_disarm(u);

        for (TimerSpec *t = u->timers; t; t = t->next) {
                usec_t base, next;

                t->elapse = 0;
                if (t->disabled)
                        continue;
                if (t->calendar) {
                        base = u->last_trigger_real ?: now_rt;
                        r = calendar_spec_next_usec(t->calendar, base, &next);
                        if (r < 0)
                                continue;
                        if (next < now_rt)
                                next = now_rt;
                        t->elapse = next;
                        next_rt = MIN(next_rt, next);
                        continue;
                }
                if (streq(t->kind, "OnActiveSec"))
                        base = u->activated_monotonic ?: now_mono;
                else if (streq(t->kind, "OnBootSec"))
                        base = m->boot_monotonic ?: m->startup_monotonic;
                else if (streq(t->kind, "OnStartupSec"))
                        base = m->startup_monotonic;
                else if (streq(t->kind, "OnUnitActiveSec")) {
                        base = MAX(service ? service->inactive_exit.monotonic : 0, u->last_trigger_monotonic);
                        if (base == 0) {
                                waiting_for_unit = true;
                                continue;
                        }
                } else if (streq(t->kind, "OnUnitInactiveSec")) {
                        base = service ? service->inactive_enter.monotonic : 0;
                        if (!service || !IN_SET(service->active_state, UNIT_INACTIVE, UNIT_FAILED) ||
                            base <= u->last_trigger_monotonic) {
                                waiting_for_unit = true;
                                continue;
                        }
                } else
                        continue;
                next = usec_add(base, t->usec);
                if (next < now_mono)
                        next = now_mono;
                t->elapse = next;
                next_mono = MIN(next_mono, next);
        }

        if (next_mono == USEC_INFINITY && next_rt == USEC_INFINITY) {
                /* Elapsed: RemainAfterElapse=no goes inactive, otherwise stay. */
                if (waiting_for_unit)
                        unit_set_state(u, UNIT_ACTIVE, "waiting");
                else if (!u->timer_remain_after_elapse) {
                        unit_set_state(u, UNIT_INACTIVE, "elapsed");
                        manager_finish_job(m, u, "done");
                } else
                        unit_set_state(u, UNIT_ACTIVE, "elapsed");
                return 0;
        }
        if (u->timer_random_usec > 0) {
                usec_t delay;
                if (u->fixed_random_delay) {
                        sd_id128_t key;
                        if (sd_id128_get_machine(&key) < 0)
                                key = SD_ID128_NULL;
                        delay = siphash24(u->name, strlen(u->name), key.bytes) % u->timer_random_usec;
                } else
                        delay = random_u64_range(u->timer_random_usec);
                next_mono = usec_add(next_mono, delay);
                next_rt = usec_add(next_rt, delay);
        }
        if (next_mono != USEC_INFINITY) {
                u->next_elapse_monotonic = next_mono;
                r = sd_event_add_time_relative(m->event, &u->timer_source_monotonic, CLOCK_MONOTONIC,
                                               usec_sub_unsigned(next_mono, now_mono),
                                               u->timer_accuracy_usec, timer_elapsed_handler, u);
                if (r < 0)
                        return r;
        }
        if (next_rt != USEC_INFINITY) {
                u->next_elapse_real = next_rt;
                r = sd_event_add_time_relative(m->event, &u->timer_source_real, CLOCK_REALTIME,
                                               usec_sub_unsigned(next_rt, now_rt),
                                               u->timer_accuracy_usec, timer_elapsed_handler, u);
                if (r < 0)
                        return r;
        }
        unit_set_state(u, UNIT_ACTIVE, "waiting");
        return 0;
}

int timer_setup_persistent(Unit *u) {
        /* Mirrors timer_setup_persistent()/timer_start() in the pinned
         * src/core/timer.c: the stamp file records the last trigger across
         * manager restarts; system mode uses /var/lib/systemd/timers, user
         * mode $XDG_DATA_HOME (or ~/.local/share)/systemd/timers. */
        _cleanup_free_ char *dir = NULL;
        const char *e;

        if (!u->timer_persistent)
                return 0;

        const char *data_root = secure_getenv("SYSTEMD_LITE_DATA");
        if (data_root)
                dir = path_join(data_root, "systemd/timers");
        else if (u->manager->user_mode) {
                e = secure_getenv("XDG_DATA_HOME");
                if (e)
                        dir = path_join(e, "systemd/timers");
                else {
                        const char *h = secure_getenv("HOME") ?: "/root";
                        dir = path_join(h, ".local/share/systemd/timers");
                }
        } else
                dir = strdup("/var/lib/systemd/timers");
        if (!dir)
                return -ENOMEM;
        _cleanup_free_ char *path = NULL;
        path = strjoin(dir, "/stamp-", u->name);
        if (!path)
                return -ENOMEM;
        free_and_replace(u->timer_stamp_path, path);

        struct stat st;
        if (stat(u->timer_stamp_path, &st) >= 0) {
                usec_t ft = timespec_load(&st.st_mtim);
                if (ft < now(CLOCK_REALTIME))
                        u->last_trigger_real = MAX(u->last_trigger_real, ft);
                else
                        log_warning("%s: not using persistent file timestamp as it is in the future.", u->name);
        } else if (errno == ENOENT)
                (void) touch_file(u->timer_stamp_path, true, USEC_INFINITY,
                                  UID_INVALID, GID_INVALID, MODE_INVALID);
        return 0;
}
