#!/usr/bin/env bash
# M1 black-box: service state machine coverage driven through real systemctl.
# Type=simple/exec/forking/oneshot, ExecStartPre/Post, ExecStop, Restart=,
# TimeoutStartSec/TimeoutStopSec, Environment/WorkingDirectory, Conflicts/Before.
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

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
# Cover setup failures on both sides of the exec handoff.
printf '%s\n' "#!$root/missing-interpreter" >"$root/bad-interpreter"
chmod +x "$root/bad-interpreter"
for type in simple exec; do
    printf '%s\n' '[Service]' "Type=$type" \
        'User=sl-m1-no-such-user' 'ExecStart=/bin/true' >"$units/bad-user-$type.service"
    printf '%s\n' '[Service]' "Type=$type" \
        "ExecStart=$root/missing-executable" >"$units/missing-exec-$type.service"
    printf '%s\n' '[Service]' "Type=$type" \
        "ExecStart=$root/bad-interpreter" >"$units/bad-interpreter-$type.service"
done
# An early main-process failure must survive a concurrent successful post hook.
printf '%s\n' '[Service]' 'Type=simple' 'ExecStart=/bin/false' \
    "ExecStartPost=/bin/sh -c 'sleep 0.2; touch $root/post-after-failure'" \
    >"$units/failing-with-post.service"
# A late main-process failure must honour its ExecStart=- prefix even after
# ExecStartPost= finished first and the main watcher was handed back.
printf '%s\n' '[Service]' 'Type=simple' \
    "ExecStart=-/bin/sh -c 'sleep 0.1; exit 1'" \
    "ExecStartPost=/bin/sh -c 'sleep 0.4; touch $root/ignored-post-done'" \
    >"$units/ignored-with-post.service"
printf '%s\n' '[Service]' 'Type=simple' \
    "ExecStart=-/bin/sh -c 'sleep 0.3; exit 7'" \
    "ExecStartPost=/bin/sh -c 'sleep 0.1; touch $root/ignored-fastpost-done'" \
    >"$units/ignored-late-failure.service"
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
    "ExecStart=/bin/sh -c 'trap \"\" TERM; touch $root/stubborn-ready; exec sleep 300'" >"$units/stubborn.service"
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
wait_state restart.service inactive
sc show restart.service -p NRestarts --value | grep -qv '^0$'

for failure in bad-user missing-exec bad-interpreter; do
    sc start "$failure-simple.service"
    wait_state "$failure-simple.service" failed
    if sc start "$failure-exec.service"; then
        echo "Type=exec unexpectedly accepted $failure" >&2
        exit 1
    fi
    wait_state "$failure-exec.service" failed
    expected=203
    if [[ $failure == bad-user ]]; then expected=217; fi
    test "$(sc show "$failure-exec.service" -p ExecMainStatus --value)" = "$expected"
done

if sc start failing-with-post.service; then
    echo "Start job succeeded despite main-process failure during ExecStartPost" >&2
    exit 1
fi
test -f "$root/post-after-failure"
test "$(sc show failing-with-post.service -p ExecMainStatus --value)" = 1

# The "-" prefix is on the main ExecStart line; its failure arrives while
# the post hook is still running.
if ! sc start ignored-with-post.service; then
    echo "Start job failed despite ExecStart=- on the failing main command" >&2
    exit 1
fi
test -f "$root/ignored-post-done"
sc show ignored-with-post.service -p Result | grep -q 'Result=success'
sc show ignored-with-post.service -p ExecMainStatus | grep -q 'ExecMainStatus=1'
# Same prefix, opposite ordering: the post hook finishes before the main
# process fails. The late failure must still be ignored.
if ! sc start ignored-late-failure.service; then
    echo "Start job failed despite ExecStart=- (post finished first)" >&2
    exit 1
fi
test -f "$root/ignored-fastpost-done"
late_ok=0
for _ in $(seq 1 50); do
    if sc show ignored-late-failure.service -p ExecMainStatus | grep -q 'ExecMainStatus=7' &&
       sc show ignored-late-failure.service -p Result | grep -q 'Result=success'; then
        late_ok=1
        break
    fi
    sleep 0.1
done
if [[ $late_ok != 1 ]]; then
    echo "ExecStart=- was not honoured for a main failure arriving after ExecStartPost" >&2
    sc show ignored-late-failure.service -p ActiveState -p Result -p ExecMainStatus >&2
    exit 1
fi

printf '%s\n' '[Unit]' "ConditionPathExists=$root/gate" '[Service]' 'Restart=always' 'RestartSec=100ms' \
    "ExecStart=/bin/sh -c 'echo run >>$root/condition-runs; rm -f $root/gate'" >"$units/gated.service"
timeout 5 systemctl start gated.service
sleep .5
test ! -e "$root/condition-runs"
test "$(sc show gated.service -p NRestarts --value)" = 0
touch "$root/gate"
sc start gated.service
wait_for 50 "$root/condition-runs"
sleep .6
wait_state gated.service inactive
test "$(wc -l <"$root/condition-runs")" = 1
sc start slow.service || true
wait_state slow.service failed
sc show slow.service -p Result | grep -q 'Result=timeout'

sc start stubborn.service
wait_for 50 "$root/stubborn-ready"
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

printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 300' 'ExecReload=/bin/false' >"$units/bad-reload.service"
printf '%s\n' '[Service]' "ExecStart=-/bin/sh -c 'while test ! -e $root/finish; do sleep .1; done; exit 7'" >"$units/ignore.service"
printf '%s\n' '[Service]' 'Type=oneshot' "EnvironmentFile=$root/missing" "ExecStart=/usr/bin/touch $root/ran" >"$units/env.service"
sc start bad-reload.service ignore.service
pid=$(sc show bad-reload.service -p MainPID --value)
if sc reload bad-reload.service; then exit 1; fi
wait_state bad-reload.service active
test "$(sc show bad-reload.service -p MainPID --value)" = "$pid"
test "$(sc show bad-reload.service -p ReloadResult --value)" = exit-code
sc daemon-reload
touch "$root/finish"
wait_state ignore.service inactive
test "$(sc show ignore.service -p Result --value)" = success
if sc start env.service; then exit 1; fi
test ! -e "$root/ran"
sed -i 's|EnvironmentFile=|EnvironmentFile=-|' "$units/env.service"
sc daemon-reload
sc start env.service
test -f "$root/ran"
# A stop hook setup failure must still terminate the original process.
touch "$root/stop-env"
printf '%s\n' '[Service]' "EnvironmentFile=$root/stop-env" 'ExecStart=/bin/sleep 300' \
    'ExecStop=/bin/true' 'ExecStopPost=/bin/true' >"$units/stop-env.service"
sc start stop-env.service
pid=$(sc show stop-env.service -p MainPID --value)
rm "$root/stop-env"
if sc stop stop-env.service; then exit 1; fi
wait_state stop-env.service failed
test "$(sc show stop-env.service -p Result --value)" = resources
test ! -d "/proc/$pid"

# Reap the main process even if the reload command exits first during stop.
printf '%s\n' '[Service]' 'TimeoutStopSec=500ms' \
    "ExecStart=/bin/sh -c 'trap \"\" TERM; touch $root/main-ready; exec sleep 300'" \
    "ExecReload=/bin/sh -c 'touch $root/control-ready; exec sleep 300'" >"$units/stop-reload.service"
sc start stop-reload.service
wait_for 50 "$root/main-ready"
pid=$(sc show stop-reload.service -p MainPID --value)
sc --no-block reload stop-reload.service
wait_for 50 "$root/control-ready"
sc stop stop-reload.service || true
test ! -d "/proc/$pid"
wait_state stop-reload.service failed

# Ignore a prefixed reload failure throughout the remaining command chain.
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 300' 'ExecReload=-/bin/false' \
    "ExecReload=/bin/sh -c 'touch $root/in-reload; while test ! -e $root/end-reload; do sleep .05; done'" \
    >"$units/ignore-reload.service"
sc start ignore-reload.service
sc --no-block reload ignore-reload.service
wait_for 50 "$root/in-reload"
test "$(sc show ignore-reload.service -p ReloadResult --value)" = success
touch "$root/end-reload"
wait_state ignore-reload.service active

# A successful reload hook cannot hide the main process's exit status.
printf '%s\n' '[Service]' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'while test ! -e $root/main-exit; do sleep .05; done; exit 7'" \
    "ExecReload=/bin/sh -c 'touch $root/main-exit; while test ! -e $root/reload-done; do sleep .05; done'" \
    "ExecStop=/bin/touch $root/reload-stopped" \
    >"$units/main-failed.service"
sc start main-failed.service
sc --no-block reload main-failed.service
for _ in $(seq 100); do
    [[ $(sc show main-failed.service -p MainPID --value) = 0 ]] && break
    sleep .05
done
test "$(sc show main-failed.service -p MainPID --value)" = 0
touch "$root/reload-done"
wait_state main-failed.service failed
test "$(sc show main-failed.service -p Result --value)" = exit-code
test "$(sc show main-failed.service -p ExecMainStatus --value)" = 7

test -f "$root/reload-stopped"

# Successful activation with no remaining main process still runs ExecStop.
for hook in /bin/true /bin/false; do
    printf '%s\n' '[Service]' Type=oneshot ExecStart=/bin/true "ExecStartPost=$hook" \
        "ExecStop=/bin/sh -c 'echo stop >>$root/sequence'" \
        "ExecStopPost=/bin/sh -c 'echo post >>$root/sequence'" >"$units/finish.service"
    sc daemon-reload
    : >"$root/sequence"
    if [[ $hook = /bin/true ]]; then
        sc start finish.service
        test "$(cat "$root/sequence")" = $'stop\npost'
    else
        if sc start finish.service; then exit 1; fi
        test "$(cat "$root/sequence")" = post
    fi
done
printf '%s\n' '[Service]' Type=oneshot ExecStart=/bin/true ExecStop=/missing \
    "ExecStopPost=/bin/touch $root/cleaned" >"$units/short.service"
if sc start short.service; then exit 1; fi
test "$(sc show short.service -p Result --value)" = resources
test -f "$root/cleaned"

echo "m1-service OK"
