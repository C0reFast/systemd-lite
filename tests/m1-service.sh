#!/usr/bin/env bash
# M1 black-box: service state machine coverage driven through real systemctl.
# Type=simple/exec/forking/oneshot, ExecStartPre/Post, ExecStop, Restart=,
# TimeoutStartSec/TimeoutStopSec, Environment/WorkingDirectory, Conflicts/Before.
set -euo pipefail

if [[ "${SL_IN_NS:-}" != 1 && "${SL_NO_NS:-}" != 1 ]]; then
    exec unshare --user --map-root-user --pid --fork --mount-proc \
        env SL_IN_NS=1 bash "$0" "$@"
fi
[[ "${SL_NO_NS:-}" = 1 ]] || mount -t tmpfs tmpfs /run
binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    [[ -n "${daemon_pid:-}" ]] && kill "$daemon_pid" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
mkdir -p "$units" "$root/wd"
sc() { systemctl --no-pager --no-ask-password "$@"; }
wait_for() { local i; for i in $(seq 1 "$1"); do [[ -e "$2" ]] && return 0; sleep 0.1; done; echo "timed out: $2" >&2; return 1; }
wait_state() { local i; for i in $(seq 1 100); do sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0; sleep 0.1; done; echo "timed out: $1 -> $2" >&2; sc show "$1" -p ActiveState -p SubState -p Result >&2; return 1; }

# hooks + environment + working directory (exec type)
printf '%s\n' '[Service]' 'Type=exec' \
    "ExecStartPre=/bin/sh -c 'printf pre >$root/order'" \
    "ExecStart=/bin/sh -c 'test -f $root/order; test \"\$M1_ENV\" = hello; pwd >$root/cwd; exec sleep 300'" \
    "ExecStartPost=/bin/sh -c 'printf post >>$root/order'" \
    "ExecStop=/bin/sh -c 'printf stop >$root/stopped'" \
    'Environment=M1_ENV=hello' "WorkingDirectory=$root/wd" 'TimeoutStartSec=5' \
    >"$units/hooks.service"
# forking with PIDFile
printf '%s\n' '[Service]' 'Type=forking' "PIDFile=$root/fork.pid" 'TimeoutStartSec=5' \
    "ExecStart=/bin/sh -c 'sleep 300 & echo \$! >$root/fork.pid'" >"$units/fork.service"
# restart policy
printf '%s\n' '[Service]' 'Type=oneshot' 'Restart=on-failure' 'RestartSec=100ms' \
    "ExecStart=/bin/sh -c 'echo r >>$root/restarts; test \$(wc -l <$root/restarts) -ge 3'" \
    >"$units/restart.service"
# start timeout -> failed
printf '%s\n' '[Service]' 'Type=notify' 'TimeoutStartSec=1' \
    "ExecStart=/bin/sh -c 'exec sleep 300'" >"$units/slow.service"
# stop timeout -> SIGKILL after TimeoutStopSec
printf '%s\n' '[Service]' 'Type=simple' 'TimeoutStopSec=1' \
    "ExecStart=/bin/sh -c 'trap \"\" TERM; exec sleep 300'" >"$units/stubborn.service"
# ExecReload + sd_notify RELOADING=1/READY=1 cycle
printf '%s\n' '[Service]' 'Type=notify' 'NotifyAccess=all' 'TimeoutStartSec=5' \
    "ExecStart=/bin/sh -c 'systemd-notify --ready; trap \"systemd-notify RELOADING=1; touch $root/reloading; while test ! -f $root/resume; do sleep 0.05; done; systemd-notify READY=1 STATUS=reloaded\" HUP; while :; do sleep 0.2; done'" \
    "ExecReload=/bin/sh -c 'printf reload >$root/reloaded'" \
    >"$units/notify.service"
# Conflicts + Before
printf '%s\n' '[Unit]' 'Conflicts=hooks.service' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' "ExecStart=/bin/sh -c 'printf c >$root/conflict'" \
    >"$units/conflict.service"
printf '%s\n' '[Unit]' 'Before=hooks.service' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' "ExecStart=/bin/sh -c 'printf b >$root/before'" \
    >"$units/early.service"
printf '%s\n' '[Unit]' 'Wants=early.service hooks.service fork.service restart.service' >"$units/default.target"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
test -S /run/systemd/private

wait_state hooks.service active
for _ in $(seq 1 50); do [[ "$(cat "$root/order")" = prepost ]] && break; sleep 0.1; done
test "$(cat "$root/order")" = prepost
test "$(cat "$root/cwd")" = "$root/wd"
test -f "$root/before"
sc show hooks.service -p Type | grep -q 'Type=exec'
sc show hooks.service -p Environment | grep -q 'M1_ENV=hello'
sc show hooks.service -p WorkingDirectory | grep -q "$root/wd"
sc stop hooks.service
test -f "$root/stopped"
wait_state fork.service active
sc show fork.service -p MainPID --value | grep -qv '^0$'
test "$(sc show fork.service -p MainPID --value)" = "$(cat "$root/fork.pid")"
wait_for 100 "$root/restarts"
for _ in $(seq 1 100); do [[ "$(wc -l <"$root/restarts")" -ge 3 ]] && break; sleep 0.1; done
test "$(wc -l <"$root/restarts")" -ge 3
wait_state restart.service active
sc show restart.service -p NRestarts --value | grep -qv '^0$'

sc start slow.service || true
wait_state slow.service failed
sc show slow.service -p Result | grep -q 'Result=timeout'

sc start stubborn.service
wait_state stubborn.service active
sc stop stubborn.service || true
wait_state stubborn.service failed
sc show stubborn.service -p Result | grep -q 'Result=timeout'

sc start notify.service
wait_state notify.service active
sc show notify.service -p CanReload --value | grep -q '^yes$'
# Drive a self-reload from the service's main process: RELOADING=1 must flip
# the unit to reloading, READY=1 back to active, without killing the main pid.
main_pid=$(sc show notify.service -p MainPID --value)
kill -HUP "$main_pid"
wait_for 50 "$root/reloading"
wait_state notify.service reloading
touch "$root/resume"
wait_state notify.service active
sc show notify.service -p StatusText --value | grep -q '^reloaded$'
# ExecReload through a real systemctl reload job.
sc reload notify.service
wait_for 50 "$root/reloaded"
wait_state notify.service active
test "$(sc show notify.service -p MainPID --value)" = "$main_pid"
sc stop notify.service
wait_state notify.service inactive

sc start conflict.service
wait_state conflict.service active
wait_state hooks.service inactive
test -f "$root/stopped"
sc stop hooks.service

echo "m1-service OK"
