/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <unistd.h>

#include "bus-common-errors.h"
#include "log.h"
#include "set.h"
#include "string-util.h"
#include "strv.h"
#include "manager-internal.h"

static int manager_pump(Manager *m, bool wait);

/* Evaluate a proposed root job without replacing the live job or emitting signals. */
static const Job* transaction_job(Unit *u, const Job *request) {
        return request && request->unit == u ? request : u->job;
}

static int collect_requirements(Unit *u, Set *accepted, Set **closure, Set **wanted, const Job *request) {
        if (set_contains(accepted, u))
                return 0;

        int r = set_ensure_put(closure, NULL, u);
        if (r <= 0)
                return r;

        const Job *job = transaction_job(u, request);
        if (job && job->ignore_requirements)
                return 0;
        for (Dependency *d = u->dependencies; d; d = d->next) {
                Unit *other;
                if (!IN_SET(d->kind, DEP_REQUIRES, DEP_WANTS, DEP_BINDS_TO))
                        continue;
                other = manager_load_unit(u->manager, d->name);
                if (!other || other->load_state != UNIT_LOADED) {
                        if (d->kind != DEP_WANTS)
                                return log_warning_errno(SYNTHETIC_ERRNO(ENOENT),
                                                         "%s: required dependency %s is not loadable.", u->name, d->name);
                        continue;
                }
                if (d->kind == DEP_WANTS)
                        r = set_ensure_put(wanted, NULL, other);
                else
                        r = collect_requirements(other, accepted, closure, wanted, request);
                if (r < 0)
                        return r;
        }
        return 0;
}

/* Validate each optional branch independently. A missing hard requirement
 * below Wants= must neither abort the parent nor publish a partial branch. */
static int collect_start_closure(Unit *root, Set **closure, const Job *request) {
        _cleanup_set_free_ Set *wanted = NULL;
        Unit *u;
        int r = collect_requirements(root, NULL, closure, &wanted, request);
        if (r < 0)
                return r;

        while ((u = set_steal_first(wanted))) {
                _cleanup_set_free_ Set *branch = NULL, *nested = NULL;

                if (set_contains(*closure, u))
                        continue;
                r = collect_requirements(u, *closure, &branch, &nested, request);
                if (r == -ENOENT)
                        continue;
                if (r < 0)
                        return r;
                r = set_move(*closure, branch);
                if (r < 0)
                        return r;
                r = set_move(wanted, nested);
                if (r < 0)
                        return r;
        }
        return 0;
}

static bool ordered_before(Unit *first, Unit *second, const Job *request) {
        const Job *a = transaction_job(first, request), *b = transaction_job(second, request);

        if ((a && a->ignore_order) || (b && b->ignore_order))
                return false;
        for (Dependency *d = first->dependencies; d; d = d->next)
                if (d->kind == DEP_BEFORE && manager_get_unit(first->manager, d->name) == second)
                        return true;
        for (Dependency *d = second->dependencies; d; d = d->next)
                if (d->kind == DEP_AFTER && manager_get_unit(second->manager, d->name) == first)
                        return true;
        return false;
}

static bool unit_has_ordering_before(Unit *first, Unit *second) {
        return ordered_before(first, second, NULL);
}

/* Check the combined ordering graph before changing any pending request.
 * An already running activation no longer waits for its predecessors. */
static int visit_transaction_order(
                Unit *u,
                Set *closure,
                bool stopping,
                Set **visiting,
                Set **done,
                const Job *request,
                Set *restarting) {

        if (set_contains(*done, u))
                return 0;
        if (stopping) {
                if (!u->deferred_stop && !set_contains(closure, u))
                        return 0;
        } else {
                bool will_start = (request && request->unit == u) ||
                                  (u->active_state == UNIT_ACTIVE && set_contains(restarting, u));

                if (!will_start && (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE))
                        return 0;
                if (!u->start_requested && !set_contains(closure, u))
                        return 0;
        }

        int r = set_ensure_put(visiting, NULL, u);
        if (r <= 0)
                return r < 0 ? r : -ELOOP;

        for (Unit *other = u->manager->units; other; other = other->next)
                if (stopping ? ordered_before(u, other, request) : ordered_before(other, u, request)) {
                        r = visit_transaction_order(other, closure, stopping, visiting, done, request, restarting);
                        if (r < 0)
                                return r;
                }
        set_remove(*visiting, u);
        return set_ensure_put(done, NULL, u);
}

int visit_order(Unit *u, Set *closure, bool stopping, Set **visiting, Set **done) {
        return visit_transaction_order(u, closure, stopping, visiting, done, NULL, NULL);
}

static bool unit_depends_on(Unit *u, DependencyKind kind, Unit *other) {
        for (Dependency *d = u->dependencies; d; d = d->next)
                if (d->kind == kind && manager_get_unit(u->manager, d->name) == other)
                        return true;
        return false;
}

static bool unit_has_activation(Unit *u) {
        return u->start_requested || IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING, UNIT_ACTIVATING);
}

static int collect_stop_closure(Unit *u, Set **closure) {
        int r = set_ensure_put(closure, NULL, u);
        if (r <= 0)
                return r;

        for (Unit *other = u->manager->units; other; other = other->next)
                if (unit_depends_on(other, DEP_PART_OF, u) ||
                    (unit_has_activation(other) &&
                     (unit_depends_on(other, DEP_REQUIRES, u) || unit_depends_on(other, DEP_REQUISITE, u) ||
                      unit_depends_on(other, DEP_BINDS_TO, u)))) {
                        r = collect_stop_closure(other, closure);
                        if (r < 0)
                                return r;
                }
        return 0;
}

void unit_propagate_state(Unit *u) {
        Manager *m = u->manager;

        bool failed = u->active_state == UNIT_FAILED;
        const char *mode = (failed ? u->failure_mode : u->success_mode) ?: "replace";

        if (failed || (u->active_state == UNIT_INACTIVE && streq_ptr(u->result, "success")))
                for (Dependency *d = u->dependencies; d; d = d->next) {
                        if (d->kind != (failed ? DEP_ON_FAILURE : DEP_ON_SUCCESS))
                                continue;
                        Unit *other = manager_load_unit(m, d->name);
                        if (!other || other == u || other->load_state != UNIT_LOADED ||
                            (other->job && (other->job->kind == JOB_START || other->job->irreversible || streq(mode, "fail"))) ||
                            streq_ptr(other->result, "start-limit-hit"))
                                continue;
                        Job *j = manager_enqueue_job(m, other, JOB_START);
                        if (j) {
                                job_set_mode(j, mode);
                                manager_queue_job(m, j);
                        }
                }
        for (Unit *other = m->units; other; other = other->next)
                if (!other->deferred_stop && !other->restart_after_stop &&
                    unit_has_activation(other) &&
                    unit_depends_on(other, DEP_BINDS_TO, u)) {
                        Job *j = manager_enqueue_job(m, other, JOB_STOP);
                        if (j)
                                manager_queue_job(m, j);
                }
}

/* Allocate every implicit job before publishing the transaction. Job.next is
 * private to this list until job_install() links it into the manager. */
static void staged_jobs_free(Job **jobs) {
        while (*jobs) {
                Job *j = *jobs;
                *jobs = j->next;
                job_free(j);
        }
}

static int stage_job(Job **jobs, Unit *u, JobKind kind, const Job *request) {
        if (u->job) {
                if (u->job->kind == kind)
                        return 0;
                if (u->job->irreversible || (request && request->fail_on_conflict))
                        return -EDEADLK;
        }
        if (!jobs) /* Validation only. */
                return 0;

        Job *j = job_new(u->manager, u, kind);
        if (!j)
                return -ENOMEM;
        j->irreversible = request && request->irreversible;
        j->dispatched = true;
        j->start_after_stop = kind == JOB_START && u->active_state == UNIT_DEACTIVATING;
        j->next = *jobs;
        *jobs = j;
        return 0;
}

static void publish_jobs(Job **jobs) {
        while (*jobs) {
                Job *j = *jobs;
                *jobs = j->next;
                if (j->unit->job)
                        manager_finish_job(j->manager, j->unit, "canceled");
                job_install(j);
        }
}

static int plan_start(Unit *root, const Job *request, Set *restarting, bool commit);

/* Dependencies determine membership, not order. Mark the entire transaction
 * before unit_stop_pending() evaluates the reverse ordering edges. */

static int schedule_stop_closure(Set *closure, Unit *root, bool restart, const Job *request, bool commit) {
        _cleanup_(staged_jobs_free) Job *jobs = NULL;
        _cleanup_set_free_ Set *visiting = NULL, *done = NULL;
        Unit *u;

        if (restart) {
                /* A conflict between two independently valid members must be
                 * detected before stopping either of them. */
                int r = plan_start(root, request, closure, false);
                if (r < 0)
                        return r;
        }

        SET_FOREACH(u, closure) {
                int r = visit_transaction_order(u, closure, true, &visiting, &done, request, NULL);
                if (r < 0)
                        return log_warning_errno(r, "%s: cannot order stop transaction: %m", u->name);
                if (u == root)
                        continue;
                if (restart && u->active_state == UNIT_ACTIVE) {
                        r = stage_job(commit ? &jobs : NULL, u, JOB_RESTART, request);
                        if (r < 0)
                                return r;
                } else if (u->job && u->job->kind != JOB_STOP &&
                           (u->job->irreversible || (request && request->fail_on_conflict)))
                        return -EDEADLK;
        }
        if (!commit)
                return 0;

        publish_jobs(&jobs);
        SET_FOREACH(u, closure) {
                if (restart && u != root && u->active_state == UNIT_ACTIVE) {
                        u->job->dispatched = true;
                        u->restart_after_stop = true;
                }
                if (u->job && u->job->kind == JOB_START && !u->job->start_after_stop)
                        manager_finish_job(u->manager, u, "canceled");
                u->deferred_stop = true;
        }
        return 0;
}

static int plan_start(Unit *root, const Job *request, Set *restarting, bool commit) {
        _cleanup_set_free_ Set *closure = NULL, *visiting = NULL, *done = NULL;
        Unit *u;
        int r = collect_start_closure(root, &closure, request);
        if (r < 0)
                return r;
        SET_FOREACH(u, restarting) {
                if (u == root || u->active_state != UNIT_ACTIVE)
                        continue;
                if (u->load_state != UNIT_LOADED)
                        return -ENOENT;
                r = collect_start_closure(u, &closure, request);
                if (r < 0)
                        return r;
        }
        SET_FOREACH(u, closure) {
                r = visit_transaction_order(u, closure, false, &visiting, &done,
                                            commit ? NULL : request, restarting);
                if (r < 0)
                        return log_warning_errno(r, "%s: cannot order start transaction: %m", root->name);
        }
        _cleanup_set_free_ Set *conflicts = NULL, *stopped = NULL;
        if (request && request->isolate)
                for (Unit *other = root->manager->units; other; other = other->next)
                        if (!set_contains(closure, other) && !other->ignore_on_isolate &&
                            (other->start_requested || !IN_SET(other->active_state, UNIT_INACTIVE, UNIT_FAILED))) {
                                r = set_ensure_put(&conflicts, NULL, other);
                                if (r < 0)
                                        return r;
                        }
        SET_FOREACH(u, closure) {
                const Job *job = transaction_job(u, request);
                if (job && job->ignore_requirements)
                        continue;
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
        }
        SET_FOREACH(u, conflicts) {
                r = collect_stop_closure(u, &stopped);
                if (r < 0)
                        return r;
        }
        _cleanup_(staged_jobs_free) Job *jobs = NULL;
        SET_FOREACH(u, stopped)
                if (set_contains(closure, u))
                        return -EDEADLK;
        SET_FOREACH(u, closure) {
                if ((u == root && request) || (set_contains(restarting, u) && u->active_state == UNIT_ACTIVE))
                        continue;
                if (u->active_state == UNIT_DEACTIVATING ||
                    (!u->job && !IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING) && u->phase == PHASE_IDLE)) {
                        r = stage_job(commit ? &jobs : NULL, u, JOB_START, request);
                        if (r < 0)
                                return r;
                } else if (u != root && u->job && u->job->kind == JOB_STOP &&
                           (u->job->irreversible || (request && request->fail_on_conflict)))
                        return -EDEADLK;
        }

        r = schedule_stop_closure(stopped, root, false, request, commit);
        if (r < 0 || !commit)
                return r;
        publish_jobs(&jobs);
        SET_FOREACH(u, closure)
                if (!IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING) && u->phase != PHASE_AUTO_RESTART) {
                        if (u->active_state == UNIT_DEACTIVATING && u->job)
                                u->job->start_after_stop = true;
                        u->start_requested = true;
                        u->start_dependency_failed = false;
                }
        return 0;
}

int request_start_closure(Unit *root) {
        return plan_start(root, root->job, NULL, true);
}

static int plan_stop(Unit *u, const Job *request, bool restart, bool commit) {
        _cleanup_set_free_ Set *visited = NULL;
        int r;

        if (request && request->triggering)
                for (Unit *other = u->manager->units; other; other = other->next) {
                        const char *name = other->socket_service ?: other->timer_unit ?: other->path_unit;
                        if (name && manager_get_unit(u->manager, name) == u) {
                                r = collect_stop_closure(other, &visited);
                                if (r < 0)
                                        return r;
                        }
                }
        r = request && request->ignore_requirements ?
                set_ensure_put(&visited, NULL, u) : collect_stop_closure(u, &visited);
        if (r < 0)
                return r;
        return schedule_stop_closure(visited, u, restart, request, commit);
}

int unit_check_job(Unit *u, JobKind kind, const char *mode) {
        Job request = { .unit = u, .kind = kind };

        job_set_mode(&request, mode);
        switch (kind) {
        case JOB_STOP:
                return plan_stop(u, &request, false, false);
        case JOB_RELOAD:
                return u->active_state == UNIT_ACTIVE ? 0 : -ENOEXEC;
        case JOB_TRY_RESTART:
                if (!IN_SET(u->active_state, UNIT_ACTIVE, UNIT_ACTIVATING, UNIT_RELOADING))
                        return 0;
                _fallthrough_;
        case JOB_RESTART:
                if (u->active_state == UNIT_ACTIVE || u->phase != PHASE_IDLE ||
                    u->main_pid > 0 || u->control_pid > 0)
                        return plan_stop(u, &request, true, false);
                _fallthrough_;
        case JOB_START:
                return plan_start(u, &request, NULL, false);
        default:
                return -EINVAL;
        }
}

int manager_apply_job(Manager *m, Unit *u, JobKind kind) {
        int r;

        if (m->shutting_down && kind != JOB_STOP)
                return -ESHUTDOWN;

        switch (kind) {
        case JOB_STOP:
                return plan_stop(u, u->job, u->restart_after_stop, true);

        case JOB_RELOAD:
                if (u->active_state != UNIT_ACTIVE)
                        return -ENOEXEC;
                if (u->notify_reload && !u->commands[PHASE_RELOAD]) {
                        if (u->main_pid <= 0)
                                return -ESRCH;
                        u->reload_begin = now(CLOCK_MONOTONIC);
                        if (kill(u->main_pid, u->reload_signal) < 0)
                                return -errno;
                        u->reload_requested = true;
                        u->reload_acknowledged = false;
                        u->reload_result = NULL;
                        unit_set_state(u, UNIT_RELOADING, "reload");
                        if (unit_arm_timeout(u, u->timeout_start_usec) < 0)
                                unit_finish_reload(u, "resources");
                        return 0;
                }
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
                        r = manager_apply_job(m, u, JOB_STOP);
                        if (r < 0)
                                u->restart_after_stop = false;
                        return r;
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
        if (kind == JOB_START && IN_SET(u->active_state, UNIT_ACTIVE, UNIT_RELOADING) && u->phase == PHASE_IDLE) {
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
                     (!IN_SET(other->active_state, UNIT_ACTIVE, UNIT_FAILED) &&
                      !(other->active_state == UNIT_RELOADING && !other->job))))
                        return false;
        }
        return true;
}

static bool stop_unneeded(Unit *u) {
        if (!u->stop_when_unneeded || u->active_state != UNIT_ACTIVE || u->job ||
            u->deferred_stop || u->manager->shutting_down)
                return false;
        for (Unit *other = u->manager->units; other; other = other->next)
                if (other != u && (unit_has_activation(other) || (other->job && other->job->kind == JOB_START)) &&
                    (unit_depends_on(other, DEP_REQUIRES, u) || unit_depends_on(other, DEP_WANTS, u) ||
                     unit_depends_on(other, DEP_BINDS_TO, u) || unit_depends_on(other, DEP_REQUISITE, u)))
                        return false;
        return manager_stop_unit(u->manager, u, false) >= 0;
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
                if (u->job && u->job->ignore_requirements)
                        break;
                if (!IN_SET(d->kind, DEP_REQUIRES, DEP_REQUISITE, DEP_BINDS_TO))
                        continue;
                Unit *other = manager_get_unit(u->manager, d->name);
                if (other && d->kind != DEP_REQUIRES && unit_has_ordering_before(other, u) &&
                    (other->start_requested || other->active_state == UNIT_ACTIVATING))
                        return false;
                if (other && other->load_state == UNIT_LOADED &&
                    (d->kind != DEP_REQUISITE || IN_SET(other->active_state, UNIT_ACTIVE, UNIT_RELOADING)) &&
                    (d->kind != DEP_BINDS_TO || !unit_has_ordering_before(other, u) ||
                     IN_SET(other->active_state, UNIT_ACTIVE, UNIT_RELOADING)) &&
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
                        progressed |= stop_unneeded(u);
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
        usec_t timestamp = now(CLOCK_MONOTONIC);
        for (;;) {
                bool progressed = false;

                manager_dispatch_jobs(m);
                for (Unit *u = m->units; u; u = u->next) {
                        if (u->state_retry_at || u->supervision_fallback)
                                unit_check_deadlines(u, timestamp);
                        progressed |= stop_unneeded(u);
                        progressed |= unit_stop_pending(u);
                        progressed |= unit_start_pending(u);
                }
                for (Unit *u = m->units; u; u = u->next)
                        if (u->path_recheck && u->active_state == UNIT_ACTIVE && !m->shutting_down) {
                                Unit *target = trigger_unit(u);
                                if (!target || target->job)
                                        continue;
                                if (path_arm(u) < 0)
                                        unit_mark_failed(u, "resources");
                                progressed = true;
                        }
                if (!progressed)
                        break;
        }
        manager_gc_units(m);
        return 0;
}
