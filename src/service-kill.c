/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

#include "bus-common-errors.h"
#include "dirent-util.h"
#include "fd-util.h"
#include "log.h"
#include "parse-util.h"
#include "process-util.h"
#include "set.h"
#include "signal-util.h"
#include "string-util.h"
#include "manager-internal.h"

/* --- killing -----------------------------------------------------------------
 * unit_kill_context()/unit_kill() in the pinned src/core/unit.c. Without
 * cgroups the "control-group" scope is approximated by the service's
 * process group (setsid() in unit_spawn) plus a best-effort walk of /proc
 * for descendants that left the group. Processes that both left the group
 * and were reparented away from the main process cannot be found; that is
 * the documented cgroup-only case. */

/* Is pid a (transitive) child of root? Bounded by the /proc snapshot. */
static bool pid_is_descendant(pid_t pid, pid_t root) {
        for (unsigned depth = 0; depth < 64 && pid > 1; depth++) {
                pid_t ppid = 0;
                if (get_process_ppid(pid, &ppid) < 0)
                        return false;
                if (ppid == root)
                        return true;
                /* Sibling services share the manager as an ancestor. */
                if (ppid == getpid_cached())
                        return false;
                pid = ppid;
        }
        return false;
}

/* Signal the whole process group of the main pid and every /proc descendant
 * of main/control, excluding the pids in `except` (already signalled) and
 * the manager itself. Returns >0 if anything was signalled. */
static int send_process_signal(pid_t pid, int sig) {
        /* KillUnit may explicitly request suspension. */
        if (IN_SET(sig, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU))
                return RET_NERRNO(kill(pid, sig));
        return kill_and_sigcont(pid, sig);
}

int unit_kill_group(Unit *u, int sig, Set *except) {
        _cleanup_closedir_ DIR *d = NULL;
        int ret = 0;
        pid_t main_pid = u->main_pid, control_pid = u->control_pid;
        /* setsid() in the child makes the group id equal to the spawned
         * pid; remember it so orphaned members stay reachable after the
         * main process was reaped (upstream keeps the cgroup instead). */
        pid_t pgid = u->main_pgid > 0 ? u->main_pgid :
                     main_pid > 0 ? main_pid : control_pid;

        if (pgid > 0 && !u->same_pgrp) {
                /* kill(-pgid) covers children and grandchildren that stayed
                 * in the group even after their parent exited. ESRCH just
                 * means the group is already gone. */
                if (kill(-pgid, sig) >= 0)
                        ret = 1;
                if (!IN_SET(sig, SIGKILL, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU))
                        (void) kill(-pgid, SIGCONT);
        }

        /* With no live roots the group signal above covers all known survivors. */
        if (main_pid <= 0 && control_pid <= 0)
                return ret;

        d = opendir("/proc");
        if (!d)
                return ret;
        FOREACH_DIRENT(de, d, break) {
                pid_t pid;
                if (parse_pid(de->d_name, &pid) < 0 || pid <= 1 || pid == getpid_cached())
                        continue;
                if (set_contains(except, PID_TO_PTR(pid)))
                        continue;
                if (pid == main_pid || pid == control_pid)
                        continue;
                /* A direct child tracked by another unit cannot be a descendant of
                 * this service. Avoid reading its parent chain on every batch stop. */
                Unit *owner = hashmap_get(u->manager->units_by_pid, PID_TO_PTR(pid));
                if (owner && owner != u && !owner->main_pid_external)
                        continue;
                /* Same group (also when SameProcessGroup=yes kept the
                 * manager's group: only descendants count then), or a
                 * descendant that called setsid() itself. */
                bool same_group = !u->same_pgrp && pgid > 0 && getpgid(pid) == pgid;
                if (!same_group &&
                    !(main_pid > 0 && pid_is_descendant(pid, main_pid)) &&
                    !(control_pid > 0 && pid_is_descendant(pid, control_pid)))
                        continue;
                if (send_process_signal(pid, sig) >= 0)
                        ret = 1;
        }
        return ret;
}

/* unit_kill_context(): returns >0 when a process worth waiting for was
 * signalled. KILL_KILL honours SendSIGKILL=; KILL_NONE never signals. */
int unit_kill_context(Unit *u, KillOperation k) {
        _cleanup_set_free_ Set *except = NULL;
        int sig, r, ret = 0;
        bool send_sighup;

        if (u->kill_mode == KILL_NONE)
                return 0;
        if (k == KILL_KILL && !u->send_sigkill)
                return 0;
        sig = k == KILL_WATCHDOG ? u->watchdog_signal :
              k == KILL_KILL ? u->final_kill_signal :
              k == KILL_RESTART && u->restart_kill_signal > 0 ? u->restart_kill_signal :
              u->kill_signal;
        send_sighup = u->send_sighup && k != KILL_KILL && sig != SIGHUP;

        if (set_ensure_allocated(&except, NULL) < 0)
                return log_oom();
        for (pid_t pid = u->main_pid; pid > 0; pid = 0) {
                r = kill_and_sigcont(pid, sig);
                if (r >= 0) {
                        ret = 1;
                        if (send_sighup)
                                (void) kill(pid, SIGHUP);
                } else if (r != -ESRCH)
                        log_warning_errno(r, "%s: failed to kill main process " PID_FMT ": %m", u->name, pid);
                (void) set_put(except, PID_TO_PTR(pid));
        }
        if (u->control_pid > 0) {
                r = kill_and_sigcont(u->control_pid, sig);
                if (r >= 0) {
                        ret = 1;
                        if (send_sighup)
                                (void) kill(u->control_pid, SIGHUP);
                } else if (r != -ESRCH)
                        log_warning_errno(r, "%s: failed to kill control process " PID_FMT ": %m", u->name, u->control_pid);
                (void) set_put(except, PID_TO_PTR(u->control_pid));
        }
        /* control-group: every signal goes to the group; mixed: only the
         * final SIGKILL does (SIGTERM went to the main process only). */
        if (u->kill_mode == KILL_CONTROL_GROUP || (u->kill_mode == KILL_MIXED && k == KILL_KILL))
                if (unit_kill_group(u, sig, except) > 0)
                        ret = 1;
        return ret;
}

/* unit_kill(): explicit client-requested KillUnit. whom=main/control target
 * only that pid; all also signals the group/descendants (SI_USER path of
 * upstream unit_kill). *-fail variants fail with NoSuchProcess when nothing
 * matched. KillMode= is not consulted here (upstream). */
int unit_kill(Unit *u, KillWhom whom, int signo, sd_bus_error *error) {
        bool killed = false;
        int r;

        if (IN_SET(whom, KILL_MAIN, KILL_MAIN_FAIL) && u->main_pid <= 0)
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No main process to kill");
        if (IN_SET(whom, KILL_CONTROL, KILL_CONTROL_FAIL) && u->control_pid <= 0)
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No control process to kill");
        if (u->main_pid <= 0 && u->control_pid <= 0 && !IN_SET(whom, KILL_ALL, KILL_ALL_FAIL))
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No matching processes to kill");

        if (IN_SET(whom, KILL_CONTROL, KILL_CONTROL_FAIL, KILL_ALL, KILL_ALL_FAIL) && u->control_pid > 0) {
                r = send_process_signal(u->control_pid, signo);
                if (r >= 0)
                        killed = true;
                else if (r != -ESRCH)
                        return sd_bus_error_set_errnof(error, r, "Failed to send signal to control process " PID_FMT ": %m", u->control_pid);
        }
        if (IN_SET(whom, KILL_MAIN, KILL_MAIN_FAIL, KILL_ALL, KILL_ALL_FAIL) && u->main_pid > 0) {
                r = send_process_signal(u->main_pid, signo);
                if (r >= 0)
                        killed = true;
                else if (r != -ESRCH)
                        return sd_bus_error_set_errnof(error, r, "Failed to send signal to main process " PID_FMT ": %m", u->main_pid);
        }
        if (IN_SET(whom, KILL_ALL, KILL_ALL_FAIL)) {
                _cleanup_set_free_ Set *except = NULL;
                if (set_ensure_allocated(&except, NULL) < 0)
                        return log_oom();
                if (u->main_pid > 0)
                        (void) set_put(except, PID_TO_PTR(u->main_pid));
                if (u->control_pid > 0)
                        (void) set_put(except, PID_TO_PTR(u->control_pid));
                if (unit_kill_group(u, signo, except) > 0)
                        killed = true;
        }
        if (!killed && IN_SET(whom, KILL_MAIN_FAIL, KILL_CONTROL_FAIL, KILL_ALL_FAIL))
                return sd_bus_error_set(error, BUS_ERROR_NO_SUCH_PROCESS, "No matching processes to kill");
        return 0;
}
