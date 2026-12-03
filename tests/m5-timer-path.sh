#!/usr/bin/env bash
# M5 black-box: timer and path activation through real systemctl.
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
mkdir -p "$units" "$root/watched"
sc() { systemctl --no-pager --no-ask-password "$@"; }
wait_for() {
    local i
    for i in $(seq 1 "$1"); do [[ -e "$2" ]] && return 0; sleep 0.1; done
    echo "timed out waiting for $2" >&2
    return 1
}
wait_state() {
    local i
    for i in $(seq 1 100); do
        sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0
        sleep 0.1
    done
    echo "timed out waiting for $1 to become $2" >&2
    return 1
}

# Monotonic timer: fires ~0.3s after activation, repeats every 0.5s.
printf '%s\n' '[Unit]' 'Description=repeat tick' \
    '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'echo x >>$root/ticks'" >"$units/tick.service"
printf '%s\n' '[Unit]' 'Description=repeat timer' \
    '[Timer]' 'OnActiveSec=300ms' 'OnUnitActiveSec=500ms' 'AccuracySec=1ms' \
    >"$units/tick.timer"
# Calendar timer: next whole second boundary.
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'printf cal >$root/cal'" >"$units/cal.service"
printf '%s\n' '[Timer]' 'OnCalendar=*-*-* *:*:*' 'AccuracySec=1ms' >"$units/cal.timer"
# Persistent calendar timer: an old stamp file must cause an immediate
# catch-up trigger on activation (timer_setup_persistent/timer_start in
# the pinned src/core/timer.c).
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'echo p >>$root/persist'" >"$units/persist.service"
printf '%s\n' '[Timer]' 'OnCalendar=*-*-* *:00:00' 'Persistent=true' 'AccuracySec=1ms' >"$units/persist.timer"
# Path units.
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'printf exists >$root/exists'" >"$units/exists.service"
printf '%s\n' '[Path]' "PathExists=$root/watched/flag" >"$units/exists.path"
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'echo c >>$root/changed'" >"$units/changed.service"
printf '%s\n' '[Path]' "PathChanged=$root/watched" >"$units/changed.path"
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'printf ne >$root/notempty'" >"$units/notempty.service"
printf '%s\n' '[Path]' "DirectoryNotEmpty=$root/watched2" >"$units/notempty.path"
mkdir -p "$root/watched2"

printf '%s\n' '[Unit]' 'Wants=tick.timer cal.timer exists.path changed.path notempty.path' \
    >"$units/multi-user.target"
ln -s multi-user.target "$units/default.target"

# Stamp from one hour ago: the hourly calendar elapse was missed.
if [[ "${SL_NO_NS:-}" = 1 ]]; then
    # No privileges at all (container mode): redirect the persistent data
    # directory, like SYSTEMD_LITE_RUNTIME does for /run.
    export SYSTEMD_LITE_DATA="$root/data"
    stampdir="$root/data/systemd/timers"
else
    # Host /var/lib is not writable by the mapped root inside the user
    # namespace; shadow it with a tmpfs (real containers have writable /var).
    mount -t tmpfs tmpfs /var/lib/systemd
    stampdir=/var/lib/systemd/timers
fi
mkdir -p "$stampdir"
touch -d '1 hour ago' "$stampdir/stamp-persist.timer"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
test -S /run/systemd/private

wait_state tick.timer active
sc show tick.timer -p SubState | grep -q 'SubState=waiting'
sc show tick.timer -p Triggers | grep -q 'tick.service'
sc show tick.service -p TriggeredBy | grep -q 'tick.timer'
sc show tick.timer -p NextElapseUSecMonotonic --value | grep -qv '^0$'
wait_for 50 "$root/ticks"
sleep 1.2
test "$(wc -l <"$root/ticks")" -ge 3
wait_for 50 "$root/cal"
sc show cal.timer -p LastTriggerUSec --value | grep -qv '^0$'

# Persistent catch-up fired even though the next hourly elapse is far away.
sc start persist.timer
wait_state persist.timer active
sc show persist.timer -p Persistent --value | grep -q '^yes$'
wait_for 50 "$root/persist"
test -e "$stampdir/stamp-persist.timer"
# The stamp must have been refreshed to (roughly) now on trigger.
python3 - "$stampdir/stamp-persist.timer" <<'EOF'
import os, sys, time
st = os.stat(sys.argv[1])
assert abs(st.st_mtime - time.time()) < 60, st.st_mtime
EOF
sc stop persist.timer
wait_state persist.timer inactive
# Stopping the timer must remove the stamp (timer_stop() upstream).
test ! -e "$stampdir/stamp-persist.timer"

# PathExists: not triggered until the file appears.
test ! -e "$root/exists"
sc show exists.path -p SubState | grep -q 'SubState=waiting'
touch "$root/watched/flag"
wait_for 50 "$root/exists"
wait_state exists.path active
sc show exists.path -p SubState | grep -q 'SubState=running'

# PathChanged: each create/delete in the directory triggers again.
wait_for 50 "$root/changed"
n1=$(wc -l <"$root/changed")
touch "$root/watched/another"
for _ in $(seq 1 50); do [[ "$(wc -l <"$root/changed")" -gt "$n1" ]] && break; sleep 0.1; done
test "$(wc -l <"$root/changed")" -gt "$n1"

# DirectoryNotEmpty on an empty dir waits, then triggers on first entry.
test ! -e "$root/notempty"
touch "$root/watched2/f"
wait_for 50 "$root/notempty"

# Stopping a timer disarms it.
sc stop tick.timer
wait_state tick.timer inactive
n2=$(wc -l <"$root/ticks")
sleep 1.2
test "$(wc -l <"$root/ticks")" -eq "$n2"
sc stop exists.path
wait_state exists.path inactive

echo "m5-timer-path OK"
