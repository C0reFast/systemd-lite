#!/usr/bin/env bash
# Service status, environment, dependencies and job modes.
set -Eeuo pipefail
trap 'echo "failure on line $LINENO: $BASH_COMMAND" >&2' ERR
source "$(dirname "$0")/require-test-container.sh"
binary=$(realpath "${1:?}")
root=$(mktemp -d)
mkdir -p "$root/units"
cd "$root/units"
unit() { local name=$1; shift; printf '%s\n' "$@" >"$name"; }
sc() { timeout 8 systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address=unix:path=/run/systemd/private call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager "$@"; }
boot() {
    "$binary" "$@" --test-mode --unit-path="$PWD" >>"$root/log" 2>&1 &
    mgr=$!
    for _ in {1..100}; do bc ListJobs >/dev/null 2>&1 && return 0; sleep .05; done
    return 1
}
cleanup() {
    local rc=$?
    if (( rc )); then cat "$root/log" >&2; fi
    kill -KILL "$mgr" 2>/dev/null || :
    wait "$mgr" 2>/dev/null || :
    rm -rf "$root"
}
state() { sc show "$1" -p ActiveState --value; }
await_state() {
    for _ in {1..100}; do [[ $(state "$1") == "$2" ]] && return 0; sleep .05; done
    return 1
}
prop() { sc show "$1" -p "$2" --value; }
fails() {
    local rc=0
    "$@" && return 1 || rc=$?
    (( rc != 124 ))
}

export SL_PRIVATE=hidden SL_PUBLIC=visible SL_UNIT=container SL_FILE=container SL_DROP=container SL_MANAGER=container
echo SL_FILE=file >"$root/env"
unit container.service '[Service]' Type=oneshot 'Environment=SL_UNIT=unit SL_FILE=unit' \
    "EnvironmentFile=$root/env" UnsetEnvironment=SL_DROP \
    'ExecStart=/bin/test "${SL_PRIVATE}" = hidden' 'ExecStart=/bin/sh -c "env >/tmp/container-env"'
unit bad.service '[Service]' Type=oneshot ExecStart=/bin/false
unit good.service '[Service]' Type=oneshot RemainAfterExit=yes SuccessExitStatus=9 \
    PassEnvironment=SL_PUBLIC 'ExecStart=/bin/sh -c "env >/tmp/vars; exit 9"' \
    'ExecStopPost=/bin/sh -c "env >/tmp/result"'
unit prevent.service '[Service]' Restart=always RestartPreventExitStatus=7 'ExecStart=/bin/sh -c "exit 7"'
unit force.service '[Service]' RestartForceExitStatus=8 RestartSec=20ms \
    'ExecStart=/bin/sh -c "if test -f /tmp/once; then exec sleep 60; fi; touch /tmp/once; exit 8"'
unit base.service '[Service]' 'ExecStart=/bin/sleep 60'
for kind in Requisite Requires BindsTo; do
    unit "$kind.service" '[Unit]' "$kind=base.service" After=base.service '[Service]' 'ExecStart=/bin/sleep 60'
done
unit skip.service '[Unit]' Requires=missing.service '[Service]' 'ExecStart=/bin/sleep 60'
unit recover.service '[Unit]' OnFailure=handler.service '[Service]' Type=oneshot ExecStart=/bin/false
unit handler.service '[Service]' Type=oneshot RemainAfterExit=yes ExecStart=/bin/true
unit alone.target '[Unit]' AllowIsolate=yes
unit wait.service '[Service]' Type=notify 'ExecStart=/bin/sleep 60'
unit jitter.timer '[Timer]' OnActiveSec=10s RandomizedDelaySec=1h Unit=base.service
unit reload.service '[Service]' Type=notify-reload TimeoutStartSec=1s 'ExecStart=/usr/bin/python3 /tmp/notify.py'
cat >/tmp/notify.py <<'PY'
import os, signal, socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ["NOTIFY_SOCKET"])
def reload_service(*_):
    s.send(f"RELOADING=1\nMONOTONIC_USEC={time.monotonic_ns()//1000}".encode())
    if not os.path.exists("/tmp/done"):
        time.sleep(.1)
        open("/tmp/done", "w").close()
        s.send(b"READY=1")
signal.signal(signal.SIGHUP, reload_service)
s.send(b"READY=1")
while True:
    signal.pause()
PY
boot --strict-environment
trap cleanup EXIT
sc start good.service
grep -qx SL_PUBLIC=visible /tmp/vars
! grep -q '^SL_PRIVATE=' /tmp/vars || exit 1
sc stop good.service
kill -TERM "$mgr"
wait "$mgr"

unit multi-user.target '[Unit]' Wants=initial.service
unit initial.service '[Service]' Type=oneshot 'ExecStart=/bin/sh -c "until test -f /tmp/ready; do sleep .05; done"'
boot
[[ $(sc show -p SystemState --value) == starting ]]
touch /tmp/ready
await_state initial.service inactive
sc set-environment SL_MANAGER=manager
sc start container.service
grep -qx SL_MANAGER=manager /tmp/container-env
grep -qx SL_PRIVATE=hidden /tmp/container-env
grep -qx SL_UNIT=unit /tmp/container-env
grep -qx SL_FILE=file /tmp/container-env
! grep -q '^SL_DROP=' /tmp/container-env || exit 1
sc unset-environment SL_MANAGER
fails sc start bad.service
[[ $(sc show -p SystemState --value) == degraded ]]
sc reset-failed
[[ $(sc show -p SystemState --value) == running ]]
sc start good.service
grep -qx SL_PUBLIC=visible /tmp/vars
grep -qx SL_PRIVATE=hidden /tmp/vars
grep -qx SL_MANAGER=container /tmp/vars
grep -Ex 'SYSTEMD_EXEC_PID=[1-9][0-9]*' /tmp/vars
grep -qx "INVOCATION_ID=$(prop good.service InvocationID)" /tmp/vars
sc stop good.service
grep -qx SERVICE_RESULT=success /tmp/result
grep -qx EXIT_STATUS=9 /tmp/result
sc start prevent.service
await_state prevent.service failed
sc start force.service
for _ in {1..80}; do [[ $(prop force.service NRestarts) == 1 ]] && break; sleep .05; done
[[ $(prop force.service NRestarts) == 1 ]]
fails sc start Requisite.service
[[ $(state base.service) == inactive ]]
sc start Requires.service
sc start Requisite.service
[[ $(prop Requisite.service Requisite) == base.service ]]
old=$(prop Requires.service MainPID)
sc restart base.service
await_state Requires.service active
[[ $(prop Requires.service MainPID) != "$old" ]]
sc stop base.service
await_state Requires.service inactive
sc start BindsTo.service
kill -KILL "$(prop base.service MainPID)"
await_state BindsTo.service inactive
sc start --job-mode=ignore-requirements skip.service
sc start reload.service
sc reload reload.service
test -f /tmp/done
fails sc reload reload.service
[[ $(prop reload.service ReloadResult) == timeout && $(state reload.service) == active ]]
deadlines=()
for _ in {1..3}; do
    sc start jitter.timer
    read -r _ next < <(busctl --address=unix:path=/run/systemd/private get-property \
        org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/jitter_2etimer \
        org.freedesktop.systemd1.Timer NextElapseUSecMonotonic)
    deadlines+=("$next")
    sc stop jitter.timer
done
python3 - "${deadlines[@]}" <<'PYTHON'
import sys,time
delays = [int(t)/1e6-time.monotonic() for t in sys.argv[1:]]
assert max(delays) > 11 and all(0 < t <= 3611 for t in delays), delays
PYTHON
sc start --no-block wait.service
fails bc StopUnit ss wait.service fail
[[ $(state wait.service) == activating ]]
sc stop wait.service
fails sc start recover.service
await_state handler.service active
sc isolate alone.target
await_state skip.service inactive

# Failure to build a transaction must leave unrelated units untouched.
unit victim.service '[Service]' 'ExecStart=/bin/sleep 60'
unit extra.service '[Service]' Type=oneshot 'ExecStart=/usr/bin/touch /tmp/extra'
unit invalid.service '[Unit]' 'Requires=missing.service extra.service' Conflicts=victim.service '[Service]' ExecStart=/bin/true
sc start victim
victim=$(prop victim MainPID)
fails sc start invalid
[[ $(prop victim MainPID) == "$victim" && ! -e /tmp/extra ]]
unit locked.service '[Service]' Type=notify 'ExecStart=/bin/sleep 60'
unit clash.service '[Unit]' Conflicts=locked.service '[Service]' ExecStart=/bin/true
bc StartUnit ss locked.service replace-irreversibly
await_state locked.service activating
fails bc StopUnit ss locked.service replace
fails sc start clash.service
[[ $(state locked.service) == activating ]]
kill -KILL "$(prop locked.service MainPID)"
await_state locked.service failed
unit pulse.timer '[Timer]' Unit=victim.service OnActiveSec=60s
sc start pulse.timer
bc StopUnit ss victim.service triggering
await_state pulse.timer inactive
await_state victim.service inactive
bc StartTransientUnit 'ssa(sv)a(sa(sv))' -- transient-exit.service fail 4 \
    Type s oneshot RemainAfterExit b true SuccessExitStatus '(aiai)' 1 6 0 \
    ExecStart 'a(sasb)' 1 /bin/sh 3 /bin/sh -c 'exit 6' false 0
await_state transient-exit.service active
[[ $(prop transient-exit.service ExecMainStatus) == 6 ]]

# A broken Wants branch does not invalidate the root or its other dependencies.
unit weak.target '[Unit]' 'Wants=invalid.service healthy.service' After=healthy.service
unit healthy.service '[Service]' Type=oneshot RemainAfterExit=yes ExecStart=/bin/true
sc start weak.target
[[ $(state healthy.service) == active ]]
[[ $(state invalid.service) != active && ! -e /tmp/extra ]]
