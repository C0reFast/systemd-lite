#!/usr/bin/env bash
# M2 black-box: real systemctl/busctl against the manager's private socket
# at /run/systemd/private inside a disposable container. No protocol mocking.
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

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
    '[Unit]' 'Description=M2 demo service' 'StartLimitIntervalSec=0' \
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

DBUS_SYSTEM_BUS_ADDRESS="tcp:host=127.0.0.1,port=12345" \
    "$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!

for _ in $(seq 1 100); do
    [[ -S /run/systemd/private ]] && break
    sleep 0.1
done
test -S /run/systemd/private

sc() { systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address="unix:path=/run/systemd/private" "$@"; }
wait_state() {
    local i
    for i in $(seq 1 100); do
        sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0
        sleep 0.1
    done
    echo "timed out waiting for $1 to become $2" >&2
    return 1
}

# NoSuchUnit error for GetUnit on a unit that was never loaded. (Once a unit
# has been loaded, GetUnit returns its path even if the file is missing;
# not-found is then expressed via LoadState/LoadError, matching systemd.
# StartUnit/StopUnit load by name upstream, so this must run before any
# job method below touches never-loaded.service.)
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager GetUnit s never-loaded.service >/dev/null 2>"$root/get.err"; then
    echo "GetUnit of a never-loaded unit should fail" >&2
    exit 1
fi
grep -q 'DBUS_SYSTEM_BUS_ADDRESS supports only unix: addresses' "$root/daemon.log"
grep -qE 'org.freedesktop.systemd1.NoSuchUnit|Unit never-loaded.service not loaded' "$root/get.err"

# masked / bad-setting load errors: bus_unit_validate_load_state() in the
# pinned src/core/dbus-unit.c. A /dev/null mask must read as UnitMasked
# ("is masked"), not NoSuchUnit; a unit with a bad setting as BadUnitSetting.
ln -s /dev/null "$units/masked.service"
printf '%s\n' '[Service]' 'Type=oneshot' >"$units/bad-setting.service"
sc show masked.service -p LoadState -p LoadError | grep -q 'LoadState=masked'
sc show masked.service -p LoadError | grep -q 'UnitMasked'
if sc start masked.service >"$root/masked.out" 2>&1; then
    echo "start of a masked unit should fail" >&2
    exit 1
fi
grep -q 'is masked' "$root/masked.out"
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartUnit ss masked.service replace >/dev/null 2>"$root/masked.err"; then
    echo "StartUnit of a masked unit should fail" >&2
    exit 1
fi
grep -qE 'org.freedesktop.systemd1.UnitMasked|Unit masked.service is masked' "$root/masked.err"
# LoadUnit only loads: it returns the path of a masked unit too (upstream
# method_load_unit -> manager_load_unit + reply_unit_path); the load state is
# read through LoadState/LoadError, and StartUnit is what reports UnitMasked.
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager LoadUnit s masked.service | grep -q 'masked_2eservice'
# LoadUnit returns the object path for a not-found unit too (the load state
# is reported through LoadState/LoadError); only invalid names are errors.
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager LoadUnit s never-loaded.service | grep -q 'never_2dloaded_2eservice'
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager LoadUnit s not-a-unit >/dev/null 2>&1; then
    echo "LoadUnit of an invalid name should fail" >&2
    exit 1
fi
sc show bad-setting.service -p LoadState | grep -q 'LoadState=bad-setting'
if sc start bad-setting.service >"$root/bad.out" 2>&1; then
    echo "start of a bad-setting unit should fail" >&2
    exit 1
fi
grep -q 'bad unit file setting' "$root/bad.out"
# StopUnit loads by name (method_start_unit_generic -> manager_load_unit),
# and bus_unit_queue_job_one() rejects JOB_STOP on an inactive unit in a load
# error state (UNIT_IS_LOAD_ERROR); the not-found cache retries the disk
# lookup, so every such stop fails with NoSuchUnit, not just the first.
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StopUnit ss never-loaded.service replace >/dev/null 2>"$root/stop.err"; then
    echo "StopUnit of a never-loaded unit should fail" >&2
    exit 1
fi
grep -qE 'NoSuchUnit|not (loaded|found)' "$root/stop.err"
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StopUnit ss never-loaded.service replace >/dev/null 2>&1; then
    echo "repeated StopUnit of a never-loaded unit should fail too" >&2
    exit 1
fi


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
sc list-units --all | grep 'demo.service' >/dev/null
sc list-units 'demo.*' | grep 'demo.service' >/dev/null

# list-unit-files (ListUnitFilesByPatterns -> ListUnitFiles fallback)
sc list-unit-files | grep 'demo.service' >/dev/null

# daemon-reload
sc daemon-reload

# not-found semantics for an unloaded unit
if sc status nonexistent.service >/dev/null 2>&1; then
    echo "status of nonexistent unit should fail" >&2
    exit 1
fi
sc show nonexistent.service -p LoadState | grep -q 'LoadState=not-found'

# busctl against the private socket: Manager methods + unit GetAll("")
case $(uname -m) in
    aarch64) architecture=arm64 ;;
    x86_64) architecture=x86-64 ;;
    *) architecture= ;;
esac
if [[ -n $architecture ]]; then
    actual=$(bc get-property org.freedesktop.systemd1 /org/freedesktop/systemd1 \
        org.freedesktop.systemd1.Manager Architecture)
    echo "$actual" | grep -Fx "s \"$architecture\""
fi
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager GetUnit s demo.service | grep -q '/org/freedesktop/systemd1/unit/demo_2eservice'
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager ListUnits | grep 'demo.service' >/dev/null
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
grep -q '"ActiveState"' <<<"$all"
grep -q '"ExecStart"' <<<"$all"
grep -q '"Type"' <<<"$all"

# Unimplemented methods must fail with the UnknownMethod error so clients
# fall back. busctl renders it as "Unknown method ... or interface ...".
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager Dump >/dev/null 2>"$root/dump.err"; then
    echo "Dump should be UnknownMethod" >&2
    exit 1
fi
grep -q 'Unknown method Dump' "$root/dump.err"

# Manager environment block: SetEnvironment / UnsetEnvironment /
# UnsetAndSetEnvironment (man/org.freedesktop.systemd1.xml). The block is
# reported by the Environment property and systemctl show-environment, and
# reaches services spawned afterwards.
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager SetEnvironment as 2 M2_ENV=one M2_KEEP=yes >/dev/null
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.DBus.Properties Get ss org.freedesktop.systemd1.Manager Environment |
   grep -q '"M2_ENV=one" "M2_KEEP=yes"'
sc show-environment | grep -q '^M2_ENV=one$'
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager UnsetEnvironment as 1 M2_ENV >/dev/null
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager UnsetAndSetEnvironment asas 1 M2_KEEP 1 M2_ENV=two >/dev/null
sc show-environment | grep -q '^M2_ENV=two$'
if sc show-environment | grep -q '^M2_KEEP='; then
    echo "UnsetAndSetEnvironment must unset M2_KEEP" >&2
    exit 1
fi
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager SetEnvironment as 1 'not an assignment' >/dev/null 2>&1; then
    echo "SetEnvironment must reject invalid assignments" >&2
    exit 1
fi
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'printf \"M2_ENV=[%%s]\\n\" \"\${M2_ENV:-unset}\" >$root/m2env.out'" \
    >"$units/m2env.service"
sc daemon-reload
sc start m2env.service
wait_for_file() { local i; for i in $(seq 1 100); do [[ -e "$1" ]] && return 0; sleep 0.1; done; echo "timed out: $1" >&2; return 1; }
wait_for_file "$root/m2env.out"
grep -q 'M2_ENV=\[two\]' "$root/m2env.out"
# systemctl set-environment / unset-environment go through the same methods.
sc set-environment M2_CLI=cli
sc show-environment | grep -q '^M2_CLI=cli$'
sc unset-environment M2_CLI
if sc show-environment | grep -q '^M2_CLI='; then
    echo "unset-environment must remove M2_CLI" >&2
    exit 1
fi

# PropertiesChanged must arrive on the private connection while the unit
# transitions; busctl monitor renders the signal payload.
(busctl --address="unix:path=/run/systemd/private" monitor \
    org.freedesktop.systemd1 >"$root/monitor" 2>&1 & echo $! >"$root/monitor.pid")
sleep 0.3
sc stop demo.service
wait_state demo.service inactive
sc start demo.service
wait_state demo.service active
for entry in manager job; do
    path=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager StartUnit ss pend.service replace | cut -d'"' -f2)
    wait_state pend.service activating
    if [[ $entry == manager ]]; then
        bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager CancelJob u "${path##*/}"
    else
        bc call org.freedesktop.systemd1 "$path" org.freedesktop.systemd1.Job Cancel
    fi
    sc stop pend.service
done
sleep 0.3
kill "$(cat "$root/monitor.pid")" 2>/dev/null || true
grep -q 'PropertiesChanged' "$root/monitor"
grep -q 'ActiveState' "$root/monitor"

test "$(grep -c '"canceled"' "$root/monitor")" -eq 2
# A closed direct connection releases its sd-bus allocations.
rss() { awk '/^VmRSS:/ {print $2}' "/proc/$daemon_pid/status"; }
before=$(rss)
# Bus clients expect the Hello reply before any other message, even when
# another client is generating job and property signals during the handshake.
(
    for _ in $(seq 30); do
        sc stop demo.service
        sc start demo.service
    done
) &
churn=$!
for _ in $(seq 150); do bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ListJobs >/dev/null; done
wait "$churn"
test "$(( $(rss) - before ))" -lt 4096

printf '%s\n' '[Unit]' 'Requires=b.target' 'After=b.target' >"$units/a.target"
printf '%s\n' '[Unit]' 'After=a.target' >"$units/b.target"
rc=0
timeout 4 systemctl start a.target || rc=$?
test "$rc" -ne 0 && test "$rc" -ne 124 || exit 1
test "$(sc show a.target -p ActiveState --value)" = inactive
echo "m2-dbus OK"
