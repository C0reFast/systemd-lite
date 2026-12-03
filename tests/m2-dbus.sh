#!/usr/bin/env bash
# M2 black-box: real systemctl/busctl against the manager's private socket
# at /run/systemd/private inside an unprivileged user+PID namespace with a
# fresh /run. No protocol mocking.
set -euo pipefail

if [[ "${SL_IN_NS:-}" != 1 && "${SL_NO_NS:-}" != 1 ]]; then
    exec unshare --user --map-root-user --pid --fork --mount-proc \
        env SL_IN_NS=1 bash "$0" "$@"
fi

[[ "${SL_NO_NS:-}" = 1 ]] || mount -t tmpfs tmpfs /run
mkdir -p /run/systemd/system

binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    [[ -n "${daemon_pid:-}" ]] && kill "$daemon_pid" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
mkdir -p "$units"

printf '%s\n' \
    '[Unit]' 'Description=M2 demo service' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'printf started >$root/started'" \
    "ExecStop=/bin/sh -c 'printf stopped >$root/stopped'" \
    >"$units/demo.service"
printf '%s\n' '[Unit]' 'Description=M2 target' 'Wants=demo.service' >"$units/demo.target"
ln -s demo.target "$units/default.target"
# A notify service that never reports READY: its start job stays pending
# until replaced or timed out.
printf '%s\n' '[Service]' 'Type=notify' 'TimeoutStartSec=30' \
    'ExecStart=/bin/sleep 300' >"$units/pend.service"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!

for _ in $(seq 1 100); do
    [[ -S /run/systemd/private ]] && break
    sleep 0.1
done
test -S /run/systemd/private

sc() { systemctl --no-pager --no-ask-password "$@"; }
wait_state() {
    local i
    for i in $(seq 1 100); do
        sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0
        sleep 0.1
    done
    echo "timed out waiting for $1 to become $2" >&2
    return 1
}

# status without GetUnit prequery: direct GetAll on the unit path.
sc status demo.service | grep -q 'M2 demo service'
sc show demo.service -p ActiveState -p SubState -p MainPID -p ExecStart | grep -q 'ActiveState=active'
sc show demo.service -p LoadState | grep -q 'LoadState=loaded'
sc show demo.service -p FragmentPath | grep -q "$units/demo.service"

# stop / start / restart through StartUnit/StopUnit/RestartUnit + JobRemoved
sc stop demo.service
test -f "$root/stopped"
sc show demo.service -p ActiveState | grep -q 'ActiveState=inactive'
rm -f "$root/started"
sc start demo.service
test -f "$root/started"
sc restart demo.service
sc show demo.service -p ActiveState | grep -q 'ActiveState=active'

# list-units (ListUnitsByPatterns with ListUnitsFiltered fallback path)
sc list-units --all | grep -q 'demo.service'
sc list-units 'demo.*' | grep -q 'demo.service'

# list-unit-files (ListUnitFilesByPatterns -> ListUnitFiles fallback)
sc list-unit-files | grep -q 'demo.service'

# daemon-reload
sc daemon-reload

# not-found semantics for an unloaded unit
if sc status nonexistent.service >/dev/null 2>&1; then
    echo "status of nonexistent unit should fail" >&2
    exit 1
fi
sc show nonexistent.service -p LoadState | grep -q 'LoadState=not-found'

# busctl against the private socket: Manager methods + unit GetAll("")
bc() { busctl --address="unix:path=/run/systemd/private" "$@"; }
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager GetUnit s demo.service | grep -q '/org/freedesktop/systemd1/unit/demo_2eservice'
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager ListUnits | grep -q 'demo.service'
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager GetUnitFileState s demo.service | grep -qE 'static|disabled|enabled'
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager GetUnitProcesses s demo.service >/dev/null
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager Subscribe >/dev/null
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager Unsubscribe >/dev/null
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager LoadUnit s demo.service | grep -q 'demo_2eservice'
# A conflicting request replaces the pending job (JOB_REPLACE semantics);
# the displaced client is told "canceled" instead of hanging forever.
(sc start pend.service >"$root/start.out" 2>&1; echo $? >"$root/start.rc") &
starter=$!
wait_state pend.service activating
sc stop pend.service
wait "$starter" || true   # the displaced start exits non-zero by design
grep -q 'canceled' "$root/start.out"
wait_state pend.service inactive
# try-restart on an active unit restarts it; on an inactive unit it is a no-op.
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager TryRestartUnit ss demo.service replace >/dev/null
wait_state demo.service active
sc stop demo.service
wait_state demo.service inactive
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager TryRestartUnit ss demo.service replace >/dev/null
wait_state demo.service inactive
sc start demo.service
wait_state demo.service active
# reload without ExecReload must fail, not hang.
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager ReloadUnit ss demo.service replace >/dev/null 2>&1; then
    echo "ReloadUnit without ExecReload should fail" >&2
    exit 1
fi

# cgroup-less statistics report the unavailable sentinel, ControlGroup is
# synthetic (never an actual host cgroup path claim).
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/demo_2eservice \
   org.freedesktop.DBus.Properties Get ss org.freedesktop.systemd1.Service MemoryCurrent |
   grep -q 't 18446744073709551615'
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/demo_2eservice \
   org.freedesktop.DBus.Properties Get ss org.freedesktop.systemd1.Service ControlGroup |
   grep -q '"/'

# GetAll("") must return properties of all interfaces on the unit object.
all=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/demo_2eservice \
      org.freedesktop.DBus.Properties GetAll s "")
echo "$all" | grep -q '"ActiveState"'
echo "$all" | grep -q '"ExecStart"'
echo "$all" | grep -q '"Type"'

# Unimplemented methods must fail with the UnknownMethod error so clients
# fall back. busctl renders it as "Unknown method ... or interface ...".
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager Dump >/dev/null 2>"$root/dump.err"; then
    echo "Dump should be UnknownMethod" >&2
    exit 1
fi
grep -q 'Unknown method Dump' "$root/dump.err"

# NoSuchUnit error for GetUnit on a unit that was never loaded. (Once a unit
# has been loaded, GetUnit returns its path even if the file is missing;
# not-found is then expressed via LoadState/LoadError, matching systemd.)
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager GetUnit s never-loaded.service >/dev/null 2>"$root/get.err"; then
    echo "GetUnit of a never-loaded unit should fail" >&2
    exit 1
fi
grep -qE 'org.freedesktop.systemd1.NoSuchUnit|Unit never-loaded.service not loaded' "$root/get.err"

# PropertiesChanged must arrive on the private connection while the unit
# transitions; busctl monitor renders the signal payload.
(busctl --address="unix:path=/run/systemd/private" monitor \
    org.freedesktop.systemd1 >"$root/monitor" 2>&1 & echo $! >"$root/monitor.pid")
sleep 0.3
sc stop demo.service
wait_state demo.service inactive
sc start demo.service
wait_state demo.service active
sleep 0.3
kill "$(cat "$root/monitor.pid")" 2>/dev/null || true
grep -q 'PropertiesChanged' "$root/monitor"
grep -q 'ActiveState' "$root/monitor"

echo "m2-dbus OK"
