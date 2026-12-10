/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "alloc-util.h"
#include "list.h"
#include "manager.h"
#include "string-util.h"

const char *job_kind_to_string(JobKind kind) {
        static const char *const names[_JOB_KIND_MAX] = {
                [JOB_START] = "start",
                [JOB_STOP] = "stop",
                [JOB_RELOAD] = "reload",
                [JOB_RESTART] = "restart",
                [JOB_TRY_RESTART] = "try-restart",
        };
        return kind < _JOB_KIND_MAX ? names[kind] : "start";
}

static void job_free(Job *j) {
        if (!j)
                return;
        free(j->path);
        free(j);
}

Job *manager_enqueue_job(Manager *m, Unit *u, JobKind kind) {
        Job *j;

        /* try-restart collapses to a no-op unless the unit is active or
         * activating (job_type_collapse in the pinned src/core/job.c).
         * Upstream still installs an anchor JOB_NOP that completes
         * immediately; callers get a job path either way. */
        if (kind == JOB_TRY_RESTART &&
            !IN_SET(u->active_state, UNIT_ACTIVE, UNIT_ACTIVATING, UNIT_RELOADING)) {
                if (u->job && !u->job->finished)
                        manager_finish_job(m, u, "canceled");
                j = new0(Job, 1);
                if (!j)
                        return NULL;
                j->manager = m;
                j->unit = u;
                j->kind = JOB_TRY_RESTART;
                j->id = m->next_job_id++;
                if (asprintf(&j->path, "/org/freedesktop/systemd1/job/%" PRIu32, j->id) < 0) {
                        job_free(j);
                        return NULL;
                }
                j->next = m->jobs;
                m->jobs = j;
                m->n_jobs++;
                u->job = j;
                bus_job_new(m, j);
                manager_finish_job(m, u, "done");
                return j;
        }

        if (u->job && !u->job->finished) {
                JobKind a = u->job->kind, b = kind;
                /* Restart absorbs an earlier start/stop/reload request
                 * (job_merging_table in src/core/job.c: RESTART wins over
                 * START/RELOAD; STOP conflicts are resolved by replacement
                 * since our modes are effectively JOB_REPLACE). */
                if (a == b)
                        return u->job;
                if (IN_SET(b, JOB_RESTART, JOB_TRY_RESTART)) {
                        /* Keep the restart pending until the unit settles;
                         * dispatch applies the stop->start sequence then. */
                        u->job->kind = JOB_RESTART;
                        return u->job;
                }
                /* Conflicting request: replace the pending job; the old
                 * client is told "canceled". */
                manager_finish_job(m, u, "canceled");
        }

        j = new0(Job, 1);
        if (!j)
                return NULL;
        j->manager = m;
        j->unit = u;
        j->kind = kind;
        j->id = m->next_job_id++;
        if (asprintf(&j->path, "/org/freedesktop/systemd1/job/%" PRIu32, j->id) < 0) {
                job_free(j);
                return NULL;
        }
        j->next = m->jobs;
        m->jobs = j;
        m->n_jobs++;
        u->job = j;
        bus_job_new(m, j);
        return j;
}

void manager_finish_job(Manager *m, Unit *u, const char *result) {
        Job *j = u->job;

        if (!j || j->finished)
                return;
        /* Convert the running restart to a start under the same job ID.
         * Clients wait for the original job to settle after both phases. */
        if (u->restart_after_stop) {
                u->restart_after_stop = false;
                if (streq(result, "done") && !m->shutting_down) {
                        j->kind = JOB_START;
                        manager_queue_job(m, j);
                        return;
                }
                if (streq(result, "done"))
                        result = "canceled";
        }
        j->finished = true;
        j->result = result;
        u->job = NULL;
        m->n_jobs--;
        bus_job_removed(m, j);
}

void manager_queue_job(Manager *m, Job *j) {
        assert(m);
        assert(j);
        if (j->queue_next || j->queue_prev || m->job_queue == j)
                return; /* already queued */
        LIST_APPEND(queue, m->job_queue, j);
}

void manager_dispatch_jobs(Manager *m) {
        assert(m);

        /* Called from the top-level loop only: applying a job may fork
         * children or finish other jobs, which must never re-enter the
         * event loop from inside a bus callback. */
        if (m->dispatching)
                return;
        m->dispatching = true;
        while (m->job_queue) {
                Job *j = m->job_queue;
                LIST_REMOVE(queue, m->job_queue, j);
                if (!j->finished && manager_apply_job(m, j->unit, j->kind) < 0 && j->unit->job == j)
                        manager_finish_job(m, j->unit, "failed");
        }
        m->dispatching = false;
        manager_jobs_gc(m);
}

void manager_jobs_gc(Manager *m) {
        Job **p = &m->jobs;
        while (*p) {
                Job *j = *p;
                if (j->finished && !j->retained) {
                        if (j->queue_next || j->queue_prev || m->job_queue == j)
                                LIST_REMOVE(queue, m->job_queue, j);
                        *p = j->next;
                        job_free(j);
                } else
                        p = &j->next;
        }
}
