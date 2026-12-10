#!/usr/bin/env bash
# M10 black-box: KillMode=/KillSignal=/SendSIGKILL=/SendSIGHUP= and KillUnit
# (systemd.kill(5), man/org.freedesktop.systemd1.xml) through real systemctl
# and busctl. Without cgroups the "control-group" scope is approximated by
# the service's process group (setsid in unit_spawn) plus a best-effort
# /proc descendant walk for processes that left the group.
set -euo pipefail

if [[ "${SL_IN_NS:-}" != 1 && "${SL_NO_NS:-}" != 1 ]]; then
    exec unshare --user --map-root-user --pid --fork --mount-proc \
        env SL_IN_NS=1 bash "$0" "$@"
fi
[[ "${SL_NO_NS:-}" = 1 ]] || mount -t tmpfs tmpfs /run
binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    for p in "${daemon_pid:-}" "${leftover_pid:-}"; do
        [[ -n "$p" ]] || continue
        kill -KILL "$p" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
mkdir -p "$units"
sc() { systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address="unix:path=/run/systemd/private" "$@"; }
wait_for() { local i; for i in $(seq 1 "${2:-100}"); do [[ -e "$1" ]] && return 0; sleep 0.1; done; echo "timed out: $1" >&2; return 1; }
wait_state() { local i; for i in $(seq 1 100); do sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0; sleep 0.1; done; echo "timed out: $1 -> $2" >&2; sc show "$1" -p ActiveState -p SubState -p Result >&2; return 1; }
wait_gone() { local i; for i in $(seq 1 100); do kill -0 "$1" 2>/dev/null || return 0; sleep 0.1; done; echo "process $1 still alive" >&2; return 1; }
alive() { kill -0 "$1" 2>/dev/null; }

# tree.sh: main shell forks a child (stays alive) and a grandchild whose
# parent exits immediately, so the grandchild is reparented to PID 1 but
# keeps the process group. Each writes its pid for the assertions.
cat >"$root/tree.sh" <<'SH'
#!/bin/sh
d=$1
printf '%s\n' $$ >"$d/main.pid"
(
    printf '%s\n' $$ >"$d/child.pid"
    exec sleep 300
) &
(
    printf '%s\n' $$ >"$d/orphan.pid"
    ( sleep 300 ) &
    printf '%s\n' "$!" >"$d/grand.pid"
) &
wait
SH
chmod +x "$root/tree.sh"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
test -S /run/systemd/private

# --- default KillMode=control-group: stop reaches group + descendants ------
mkdir -p "$root/cg"
printf '%s\n' '[Service]' 'Type=simple' 'TimeoutStopSec=3' \
    "ExecStart=/bin/sh $root/tree.sh $root/cg" >"$units/cg.service"
sc start cg.service
wait_state cg.service active
wait_for "$root/cg/grand.pid"
main=$(cat "$root/cg/main.pid"); grand=$(cat "$root/cg/grand.pid")
sc show cg.service -p KillMode -p KillSignal -p FinalKillSignal -p SendSIGKILL -p SendSIGHUP |
    grep -q '^KillMode=control-group$'
sc show cg.service -p KillSignal | grep -q "^KillSignal=15$"
sc stop cg.service
wait_state cg.service inactive
wait_gone "$main"
wait_gone "$grand"

# --- KillMode=process: only the main process is signalled -------------------
mkdir -p "$root/proc"
printf '%s\n' '[Service]' 'Type=simple' 'KillMode=process' 'TimeoutStopSec=1' \
    "ExecStart=/bin/sh $root/tree.sh $root/proc" >"$units/proc.service"
sc start proc.service
wait_state proc.service active
wait_for "$root/proc/grand.pid"
main=$(cat "$root/proc/main.pid"); grand=$(cat "$root/proc/grand.pid")
leftover_pid=$grand
sc stop proc.service
wait_state proc.service inactive
wait_gone "$main"
sleep 0.3
alive "$grand"
kill -KILL "$grand"; leftover_pid=

# --- KillMode=mixed: SIGTERM to main, SIGKILL to the rest after it exits ----
mkdir -p "$root/mixed"
printf '%s\n' '[Service]' 'Type=simple' 'KillMode=mixed' 'TimeoutStopSec=3' \
    "ExecStart=/bin/sh $root/tree.sh $root/mixed" >"$units/mixed.service"
sc start mixed.service
wait_state mixed.service active
wait_for "$root/mixed/grand.pid"
main=$(cat "$root/mixed/main.pid"); grand=$(cat "$root/mixed/grand.pid")
sc stop mixed.service
wait_state mixed.service inactive
wait_gone "$main"
wait_gone "$grand"

# --- KillMode=none: nothing is signalled on stop ----------------------------
mkdir -p "$root/none"
printf '%s\n' '[Service]' 'Type=simple' 'KillMode=none' 'TimeoutStopSec=1' \
    "ExecStart=/bin/sh $root/tree.sh $root/none" >"$units/none.service"
sc start none.service
wait_state none.service active
wait_for "$root/none/grand.pid"
main=$(cat "$root/none/main.pid"); grand=$(cat "$root/none/grand.pid")
leftover_pid=$main
sc stop none.service
wait_state none.service inactive
sleep 0.3
alive "$main"
alive "$grand"
kill -KILL "$main" "$grand" 2>/dev/null || true; leftover_pid=

# --- KillSignal= / FinalKillSignal= / SendSIGKILL= ---------------------------
# KillSignal=SIGUSR1 with a handler that exits: stop uses it, not SIGTERM.
printf '%s\n' '[Service]' 'Type=simple' 'KillSignal=SIGUSR1' 'TimeoutStopSec=3' \
    "ExecStart=/bin/sh -c 'trap \"exit 0\" USR1; echo \$\$\$\$ >$root/sig.pid; while :; do sleep 0.2; done'" \
    >"$units/sig.service"
sc start sig.service
wait_state sig.service active
wait_for "$root/sig.pid"
sc show sig.service -p KillSignal | grep -q "^KillSignal=10$"
sc stop sig.service
wait_state sig.service inactive
wait_gone "$(cat "$root/sig.pid")"
# SendSIGKILL=no: a stubborn service is not SIGKILLed after TimeoutStopSec;
# the unit fails with Result=timeout and the process survives.
printf '%s\n' '[Service]' 'Type=simple' 'SendSIGKILL=no' 'TimeoutStopSec=1' \
    "ExecStart=/bin/sh -c 'trap \"\" TERM; echo \$\$\$\$ >$root/nokill.pid; while :; do sleep 0.2; done'" \
    >"$units/nokill.service"
sc start nokill.service
wait_state nokill.service active
wait_for "$root/nokill.pid"
leftover_pid=$(cat "$root/nokill.pid")
sc stop nokill.service || true
wait_state nokill.service failed
sc show nokill.service -p Result | grep -q '^Result=timeout$'
alive "$leftover_pid"
kill -KILL "$leftover_pid"; leftover_pid=

# --- KillUnit: whom=main/control/all, *-fail variants -----------------------
mkdir -p "$root/ku"
printf '%s\n' '[Service]' 'Type=simple' 'KillMode=process' \
    "ExecStart=/bin/sh $root/tree.sh $root/ku" >"$units/ku.service"
sc start ku.service
wait_state ku.service active
wait_for "$root/ku/grand.pid"
main=$(cat "$root/ku/main.pid"); grand=$(cat "$root/ku/grand.pid")
leftover_pid=$grand
# main: only the main process; the grandchild survives (KillMode=process
# does not apply to explicit KillUnit, upstream unit_kill()).
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/ku_2eservice \
    org.freedesktop.systemd1.Unit Kill si main "15"
wait_gone "$main"
alive "$grand"
# control: no control process -> NoSuchProcess
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/ku_2eservice \
      org.freedesktop.systemd1.Unit Kill si control "15" >/dev/null 2>"$root/ctl.err"; then
    echo "Kill control without a control process must fail" >&2
    exit 1
fi
grep -qi 'no control process to kill' "$root/ctl.err"
# all: remaining descendants are signalled too
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/ku_2eservice \
    org.freedesktop.systemd1.Unit Kill si all "15"
wait_gone "$grand"; leftover_pid=
# SIGTERM is a clean daemon exit upstream (is_clean_exit(), EXIT_CLEAN_DAEMON),
# so the externally killed main process settles the unit inactive/dead with
# Result=success, not failed.
wait_state ku.service inactive
sc show ku.service -p Result | grep -q '^Result=success$'
# *-fail on a settled unit: NoSuchProcess
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/ku_2eservice \
      org.freedesktop.systemd1.Unit Kill si main-fail "15" >/dev/null 2>"$root/fail.err"; then
    echo "Kill main-fail without a main process must fail" >&2
    exit 1
fi
grep -qi 'no main process to kill' "$root/fail.err"
# invalid whom / signal are InvalidArgs
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/ku_2eservice \
      org.freedesktop.systemd1.Unit Kill si bogus 15 >/dev/null 2>&1; then
    echo "invalid whom must fail" >&2
    exit 1
fi
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/ku_2eservice \
      org.freedesktop.systemd1.Unit Kill si all 0 >/dev/null 2>&1; then
    echo "invalid signal must fail" >&2
    exit 1
fi
# systemctl kill --kill-whom=main -s SIGUSR1 with a handler
printf '%s\n' '[Service]' 'Type=simple' \
    "ExecStart=/bin/sh -c 'trap \"printf usr1 >$root/usr1.got\" USR1; echo \$\$\$\$ >$root/ku2.pid; while :; do sleep 0.2; done'" \
    >"$units/ku2.service"
sc start ku2.service
wait_state ku2.service active
wait_for "$root/ku2.pid"
sc kill --kill-whom=main -s SIGUSR1 ku2.service
wait_for "$root/usr1.got"
sc stop ku2.service
wait_state ku2.service inactive

# --- transient KillMode via StartTransientUnit (broker sends process) -------
mkdir -p "$root/tr"
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    m10-tr.service fail \
    3 Type s simple KillMode s process \
      ExecStart 'a(sasb)' 1 /bin/sh 4 /bin/sh "$root/tree.sh" "$root/tr" "" false \
    0 >/dev/null
wait_state m10-tr.service active
wait_for "$root/tr/grand.pid"
main=$(cat "$root/tr/main.pid"); grand=$(cat "$root/tr/grand.pid")
leftover_pid=$grand
sc show m10-tr.service -p KillMode | grep -q '^KillMode=process$'
sc stop m10-tr.service
wait_state m10-tr.service inactive
wait_gone "$main"
alive "$grand"
kill -KILL "$grand"; leftover_pid=

echo "m10-kill OK"
