/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "alloc-util.h"
#include "list.h"
#include "manager.h"
#include "string-util.h"
#include "strv.h"

const char* job_kind_to_string(JobKind kind) {
        static const char *const names[] = {
                [JOB_START] = "start",
                [JOB_STOP] = "stop",
                [JOB_RELOAD] = "reload",
                [JOB_RESTART] = "restart",
                [JOB_TRY_RESTART] = "try-restart",
        };
        return kind >= 0 && (size_t) kind < ELEMENTSOF(names) ? names[kind] : "start";
}

Job* job_free(Job *j) {
        if (!j)
                return NULL;
        sd_event_source_disable_unref(j->timeout_source);
        hashmap_remove_value(j->manager->jobs_by_id, UINT32_TO_PTR(j->id), j);
        free(j->path);
        return mfree(j);
}

Job* job_new(Manager *m, Unit *u, JobKind kind) {
        Job *j = new0(Job, 1);
        if (!j)
                return NULL;
        j->manager = m;
        j->unit = u;
        j->kind = kind;
        j->id = m->next_job_id++;
        if (hashmap_ensure_put(&m->jobs_by_id, NULL, UINT32_TO_PTR(j->id), j) < 0)
                return job_free(j);
        if (asprintf(&j->path, "/org/freedesktop/systemd1/job/%" PRIu32, j->id) < 0)
                return job_free(j);
        return j;
}

void job_set_mode(Job *j, const char *mode) {
        j->irreversible = streq(mode, "replace-irreversibly");
        j->ignore_order = streq(mode, "ignore-dependencies");
        j->ignore_requirements = j->ignore_order || streq(mode, "ignore-requirements");
        j->isolate = streq(mode, "isolate");
        j->triggering = streq(mode, "triggering");
        j->fail_on_conflict = streq(mode, "fail");
}

static int job_timeout_handler(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
        Job *j = ASSERT_PTR(userdata);

        if (!j->finished && j->unit->job == j)
                manager_finish_job(j->manager, j->unit, "timeout");
        return 0;
}

void job_install(Job *j) {
        Manager *m = j->manager;

        assert(!j->unit->job);
        j->next = m->jobs;
        m->jobs = j;
        m->n_jobs++;
        j->unit->job = j;
        usec_t timeout = j->unit->job_timeout_usec;
        if (timeout > 0 && timeout != USEC_INFINITY) {
                int r = sd_event_add_time_relative(m->event, &j->timeout_source, CLOCK_MONOTONIC,
                                                   timeout, 1, job_timeout_handler, j);
                if (r < 0)
                        log_warning_errno(r, "%s: cannot arm job timeout: %m", j->unit->name);
        }
        bus_job_new(m, j);
}

bool job_is_waiting(Job *j) {
        /* The stop and start halves of a restart share one running job. */
        if (j->restart_start)
                return false;
        return !j->dispatched || j->start_after_stop || j->unit->deferred_stop ||
               (j->unit->start_requested && j->unit->phase == PHASE_IDLE);
}

Job* manager_enqueue_job(Manager *m, Unit *u, JobKind kind) {
        bool start_after_stop = kind == JOB_START && u->active_state == UNIT_DEACTIVATING;
        bool noop = kind == JOB_TRY_RESTART &&
                    !IN_SET(u->active_state, UNIT_ACTIVE, UNIT_ACTIVATING, UNIT_RELOADING);

        if (!noop && u->job && u->job->kind == kind) {
                u->job->start_after_stop |= start_after_stop;
                return u->job;
        }
        Job *j = job_new(m, u, kind);
        if (!j)
                return NULL;
        if (noop && u->job) {
                /* Return a separate completed job without displacing a running stop. */
                Job *running = u->job;
                u->job = NULL;
                job_install(j);
                j->finished = true;
                j->result = "done";
                m->n_jobs--;
                bus_job_removed(m, j);
                u->job = running;
                return j;
        }
        if (u->job)
                manager_finish_job(m, u, "canceled");
        j->start_after_stop = start_after_stop;
        job_install(j);
        if (noop)
                manager_finish_job(m, u, "done");
        return j;
}

void manager_finish_job(Manager *m, Unit *u, const char *result) {
        Job *j = u->job;

        if (!j || j->finished)
                return;
        if (STR_IN_SET(result, "canceled", "timeout")) {
                u->deferred_stop = false;
                if (u->phase == PHASE_IDLE && u->start_requested) {
                        u->start_dependency_failed = true;
                        u->start_requested = false;
                        /* A canceled activation never changes state to rearm its listeners. */
                        if (!m->shutting_down)
                                unit_resume_triggers(u);
                }
        }
        /* Run the start phase under the original job ID and JobType. */
        if (u->restart_after_stop) {
                u->restart_after_stop = false;
                if (streq(result, "done") && !m->shutting_down) {
                        j->restart_start = true;
                        j->dispatched = false;
                        manager_queue_job(m, j);
                        return;
                }
                if (streq(result, "done"))
                        result = "canceled";
        }
        j->timeout_source = sd_event_source_disable_unref(j->timeout_source);
        j->finished = true;
        j->result = result;
        u->job = NULL;
        m->n_jobs--;
        bus_job_removed(m, j);
}

void manager_queue_job(Manager *m, Job *j) {
        assert(m);
        assert(j);
        if (j->finished || j->dispatched || j->queue_next || j->queue_prev || m->job_queue == j)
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
                j->dispatched = true;
                JobKind operation = j->restart_start ? JOB_START : j->kind;
                if (!j->finished && manager_apply_job(m, j->unit, operation) < 0 && j->unit->job == j)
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
