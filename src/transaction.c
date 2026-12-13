/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <unistd.h>


#include "bus-common-errors.h"
#include "log.h"
#include "set.h"
#include "string-util.h"
#include "strv.h"

extern char **environ;
#include "manager-internal.h"

static bool unit_has_ordering_before(Unit *first, Unit *second);
static int manager_pump(Manager *m, bool wait);

static int collect_start_closure(Unit *u, Set **closure) {
        int r = set_ensure_put(closure, NULL, u);
        if (r <= 0)
                return r;

        for (Dependency *d = u->dependencies; d; d = d->next) {
                Unit *other;
                if (!IN_SET(d->kind, DEP_REQUIRES, DEP_WANTS, DEP_BINDS_TO))
                        continue;
                other = manager_load_unit(u->manager, d->name);
                if (!other || other->load_state != UNIT_LOADED) {
                        if (d->kind == DEP_REQUIRES)
                                log_warning("%s: required dependency %s is not loadable.", u->name, d->name);
                        continue;
                }
                r = collect_start_closure(other, closure);
                if (r < 0)
                        return r;
        }
        return 0;
}

static bool unit_has_ordering_before(Unit *first, Unit *second) {
        for (Dependency *d = first->dependencies; d; d = d->next)
                if (d->kind == DEP_BEFORE && manager_get_unit(first->manager, d->name) == second)
                        return true;
        for (Dependency *d = second->dependencies; d; d = d->next)
                if (d->kind == DEP_AFTER && manager_get_unit(second->manager, d->name) == first)
                        return true;
        return false;
}

/* Check the combined ordering graph before changing any pending request.
 * An already running activation no longer waits for its predecessors. */
int visit_order(Unit *u, Set *closure, bool stopping, Set **visiting, Set **done) {
        if (set_contains(*done, u))
                return 0;
        if (stopping) {
                if (!u->deferred_stop && !set_contains(closure, u))
                        return 0;
        } else if (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE ||
                   (!u->start_requested && !set_contains(closure, u)))
                return 0;
        int r = set_ensure_put(visiting, NULL, u);
        if (r <= 0)
                return r < 0 ? r : -ELOOP;

        for (Unit *other = u->manager->units; other; other = other->next)
                if (stopping ? unit_has_ordering_before(u, other) : unit_has_ordering_before(other, u)) {
                        r = visit_order(other, closure, stopping, visiting, done);
                        if (r < 0)
                                return r;
                }
        set_remove(*visiting, u);
        return set_ensure_put(done, NULL, u);
}

static bool unit_depends_on(Unit *u, DependencyKind kind, Unit *other) {
        for (Dependency *d = u->dependencies; d; d = d->next)
                if (d->kind == kind && manager_get_unit(u->manager, d->name) == other)
                        return true;
        return false;
}

static int collect_stop_closure(Unit *u, Set **closure) {
        int r = set_ensure_put(closure, NULL, u);
        if (r <= 0)
                return r;

        for (Unit *other = u->manager->units; other; other = other->next)
                if (unit_depends_on(other, DEP_PART_OF, u)) {
                        r = collect_stop_closure(other, closure);
                        if (r < 0)
                                return r;
                }
        return 0;
}

/* PartOf determines membership, not order. Mark the entire transaction
 * before unit_stop_pending() evaluates the reverse ordering edges. */
static int schedule_stop_closure(Set *closure, Unit *restart_root) {
        _cleanup_set_free_ Set *visiting = NULL, *done = NULL;
        Unit *u;

        SET_FOREACH(u, closure) {
                int r = visit_order(u, closure, true, &visiting, &done);
                if (r < 0)
                        return log_warning_errno(r, "%s: cannot order stop transaction: %m", u->name);
        }
        SET_FOREACH(u, closure) {
                if (restart_root && u != restart_root && u->active_state == UNIT_ACTIVE) {
                        Job *j = manager_enqueue_job(u->manager, u, JOB_RESTART);
                        if (!j)
                                return -ENOMEM;
                        /* The parent transaction dispatches this restart directly.
                         * deferred_stop records any remaining ordering wait. */
                        j->dispatched = true;
                        u->restart_after_stop = true;
                }
                if (u->job && u->job->kind == JOB_START && !u->job->start_after_stop)
                        manager_finish_job(u->manager, u, "canceled");
                u->deferred_stop = true;
        }
        return 0;
}

int request_start_closure(Unit *root) {
        _cleanup_set_free_ Set *closure = NULL, *visiting = NULL, *done = NULL;
        Unit *u;
        int r = collect_start_closure(root, &closure);
        if (r < 0)
                return r;
        SET_FOREACH(u, closure) {
                r = visit_order(u, closure, false, &visiting, &done);
                if (r < 0)
                        return log_warning_errno(r, "%s: cannot order start transaction: %m", root->name);
        }
        _cleanup_set_free_ Set *conflicts = NULL, *stopped = NULL;
        SET_FOREACH(u, closure)
                for (Unit *other = root->manager->units; other; other = other->next) {
                        if (!unit_depends_on(u, DEP_CONFLICTS, other) &&
                            !unit_depends_on(other, DEP_CONFLICTS, u))
                                continue;
                        if (set_contains(closure, other))
                                return -EDEADLK;
                        if (!IN_SET(other->active_state, UNIT_INACTIVE, UNIT_FAILED) || other->start_requested) {
                                r = set_ensure_put(&conflicts, NULL, other);
                                if (r < 0)
                                        return r;
                        }
                }
        SET_FOREACH(u, conflicts) {
                r = collect_stop_closure(u, &stopped);
                if (r < 0)
                        return r;
        }
        r = schedule_stop_closure(stopped, NULL);
        if (r < 0)
                return r;
        SET_FOREACH(u, closure)
                if (u->active_state != UNIT_ACTIVE && u->phase != PHASE_AUTO_RESTART) {
                        if (u->active_state == UNIT_DEACTIVATING) {
                                if (!manager_enqueue_job(u->manager, u, JOB_START))
                                        return -ENOMEM;
                        } else if (!u->job && u->phase == PHASE_IDLE) {
                                Job *j = manager_enqueue_job(u->manager, u, JOB_START);
                                if (!j)
                                        return -ENOMEM;
                                j->dispatched = true;
                        }
                        u->start_requested = true;
                        u->start_dependency_failed = false;
                }
        return 0;
}

int manager_apply_job(Manager *m, Unit *u, JobKind kind) {
        int r;

        if (m->shutting_down && kind != JOB_STOP)
                return -ESHUTDOWN;

        switch (kind) {
        case JOB_STOP: {
                _cleanup_set_free_ Set *visited = NULL;
                r = collect_stop_closure(u, &visited);
                if (r < 0)
                        return r;
                return schedule_stop_closure(visited, u->restart_after_stop ? u : NULL);
        }

        case JOB_RELOAD:
                if (u->active_state != UNIT_ACTIVE)
                        return -ENOEXEC;
                if (!u->commands[PHASE_RELOAD])
                        return -ENOTSUP;
                u->reload_requested = true;
                u->reload_result = NULL;
                if (unit_begin_phase(u, PHASE_RELOAD) < 0)
                        unit_finish_reload(u, "resources");
                return 0;

        case JOB_RESTART:
        case JOB_TRY_RESTART:
                /* try-restart on an inactive unit is a no-op in systemd. */
                if (kind == JOB_TRY_RESTART &&
                    !IN_SET(u->active_state, UNIT_ACTIVE, UNIT_ACTIVATING, UNIT_RELOADING)) {
                        manager_finish_job(m, u, "done");
                        return 0;
                }
                if (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE ||
                    u->main_pid > 0 || u->control_pid > 0) {
                        /* Stop first; manager_finish_job() queues the start
                         * follow-up once the unit has settled. */
                        u->restart_after_stop = true;
                        return manager_apply_job(m, u, JOB_STOP);
                }
                break; /* fall through to start */

        case JOB_START:
                if (u->active_state == UNIT_DEACTIVATING && u->job && u->job->kind == JOB_START) {
                        u->job->start_after_stop = true;
                        return 0;
                }
                break;

        default:
                return -EINVAL;
        }

        if (u->load_state == UNIT_MASKED)
                return -ESHUTDOWN;
        if (u->load_state != UNIT_LOADED)
                return -ENOENT;
        if (u->phase == PHASE_AUTO_RESTART) {
                u->timeout_source = sd_event_source_disable_unref(u->timeout_source);
                u->phase = PHASE_IDLE;
        }

        r = request_start_closure(u);
        if (r < 0) {
                u->start_dependency_failed = true;
                unit_resume_triggers(u);
                return r;
        }

        /* An already-settled unit completes its start job immediately
         * (upstream job_install: a start on an active unit is a no-op that
         * still finishes the job); otherwise the pending job would never
         * be dispatched and the client would hang. */
        if (kind == JOB_START && u->active_state == UNIT_ACTIVE && u->phase == PHASE_IDLE) {
                u->start_requested = false;
                manager_finish_job(m, u, "done");
        }

        return manager_run_pending(m);
}

static int manager_run_transaction(Manager *m, Unit *u, JobKind kind) {
        Job *j;
        int r;

        /* Keep the result through the job GC runs in the synchronous pump. */
        j = manager_enqueue_job(m, u, kind);
        if (!j)
                return -ENOMEM;
        j->retained = true;
        r = manager_apply_job(m, u, kind);
        if (r < 0)
                manager_finish_job(m, u, "failed");
        else
                r = manager_pump(m, /* wait= */ true);
        if (r >= 0 && !streq_ptr(j->result, "done"))
                r = -EIO;
        j->retained = false;
        manager_jobs_gc(m);
        return r;
}

int manager_start_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_START);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_START);
}

int manager_stop_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_STOP);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_STOP);
}

int manager_restart_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_RESTART);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_RESTART);
}

int manager_reload_unit(Manager *m, Unit *u, bool wait) {
        if (!wait) {
                Job *j = manager_enqueue_job(m, u, JOB_RELOAD);
                if (!j)
                        return -ENOMEM;
                manager_queue_job(m, j);
                return 0;
        }
        return manager_run_transaction(m, u, JOB_RELOAD);
}

bool unit_is_busy(Unit *u) {
        return u->deferred_stop || u->start_requested || u->phase != PHASE_IDLE ||
               u->main_pid > 0 || u->control_pid > 0;
}

static bool unit_ordering_ready(Unit *u) {
        for (Unit *other = u->manager->units; other; other = other->next) {
                if (other == u || !unit_is_busy(other))
                        continue;
                if ((other->deferred_stop || other->phase == PHASE_STOPPING) && unit_has_ordering_before(u, other))
                        return false;
                if (unit_has_ordering_before(other, u) &&
                    (other->start_requested || other->deferred_stop ||
                     !IN_SET(other->active_state, UNIT_ACTIVE, UNIT_FAILED)))
                        return false;
        }
        return true;
}

static bool unit_stop_pending(Unit *u) {
        if (!u->deferred_stop)
                return false;
        for (Unit *other = u->manager->units; other; other = other->next)
                if (other != u && (other->phase == PHASE_STOPPING || other->deferred_stop) &&
                    unit_has_ordering_before(u, other))
                        return false;
        u->deferred_stop = false;
        (void) unit_stop_now(u);
        return true;
}

static bool unit_start_pending(Unit *u) {
        if (!u->start_requested || u->deferred_stop || u->load_state != UNIT_LOADED ||
            u->phase != PHASE_IDLE || u->main_pid > 0 || u->control_pid > 0 ||
            u->active_state == UNIT_ACTIVE)
                return false;

        for (Dependency *d = u->dependencies; d; d = d->next) {
                if (!IN_SET(d->kind, DEP_REQUIRES, DEP_BINDS_TO))
                        continue;
                Unit *other = manager_get_unit(u->manager, d->name);
                if (other && other->load_state == UNIT_LOADED &&
                    (!unit_has_ordering_before(other, u) || other->start_requested ||
                     (other->active_state != UNIT_FAILED && !other->start_dependency_failed)))
                        continue;

                u->start_requested = false;
                u->start_dependency_failed = true;
                manager_finish_job(u->manager, u, "dependency");
                unit_resume_triggers(u);
                return true;
        }

        if (!unit_ordering_ready(u))
                return false;
        if (unit_start_now(u) < 0)
                unit_mark_failed(u, "resources");
        return true;
}

bool manager_has_pending_work(Manager *m) {
        for (Unit *u = m->units; u; u = u->next)
                if (u->deferred_stop || u->start_requested || u->phase != PHASE_IDLE ||
                    u->control_pid > 0 ||
                    (u->main_pid > 0 && u->active_state != UNIT_ACTIVE))
                        return true;
        return false;
}

static int manager_pump(Manager *m, bool wait) {
        usec_t deadline = usec_add(now(CLOCK_MONOTONIC), 120 * USEC_PER_SEC);

        assert(!m->dispatching);

        for (;;) {
                bool progressed = false;

                manager_dispatch_jobs(m);

                for (Unit *u = m->units; u; u = u->next) {
                        progressed |= unit_stop_pending(u);
                        progressed |= unit_start_pending(u);
                }

                if (!manager_has_pending_work(m))
                        return 0;
                if (!wait && !progressed)
                        return 1; /* work left for the daemon loop */
                if (now(CLOCK_MONOTONIC) > deadline)
                        return -ETIMEDOUT;

                int r = sd_event_run(m->event, 100 * USEC_PER_MSEC);
                if (r < 0)
                        return r;
        }
}

int manager_run_pending(Manager *m) {
        /* Non-blocking slice for the daemon loop: start whatever is ready,
         * dispatch due events, return. Applying a job can mark more units
         * start_requested (Wants/Requires closure), so rescan until no unit
         * can progress; a single pass would start a service before the
         * sockets appended later in the unit list got their start job. */
        for (;;) {
                bool progressed = false;

                manager_dispatch_jobs(m);
                for (Unit *u = m->units; u; u = u->next) {
                        progressed |= unit_stop_pending(u);
                        progressed |= unit_start_pending(u);
                }
                if (!progressed)
                        break;
        }
        manager_gc_units(m);
        return 0;
}
