#!/usr/bin/env bash
# M5 black-box: timer and path activation through real systemctl.
set -euo pipefail
trap 'echo "failure on line $LINENO: $BASH_COMMAND" >&2' ERR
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
printf '%s\n' '[Unit]' 'Description=repeat tick' 'StartLimitIntervalSec=0' \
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
export SYSTEMD_LITE_DATA="$root/data"
stampdir="$SYSTEMD_LITE_DATA/systemd/timers"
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

printf '%s\n' '[Timer]' 'OnActiveSec=1h' 'AccuracySec=1ms' >"$units/edited.timer"
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/usr/bin/touch $root/edited" >"$units/edited.service"
sc start edited.timer
sed -i 's/OnActiveSec=1h/OnActiveSec=100ms/' "$units/edited.timer"
n1=$(wc -l <"$root/ticks")
sc daemon-reload
wait_for 50 "$root/edited"
for _ in $(seq 50); do
    [[ $(wc -l <"$root/ticks") -ge $((n1 + 2)) ]] && break
    sleep .1
done
test "$(wc -l <"$root/ticks")" -ge "$((n1 + 2))"

# Stopping a timer disarms it.
sc stop tick.timer
wait_state tick.timer inactive
n2=$(wc -l <"$root/ticks")
sleep 1.2
test "$(wc -l <"$root/ticks")" -eq "$n2"
sc stop exists.path
wait_state exists.path inactive

touch "$root/existing-file"
printf '%s\n' '[Path]' "PathChanged=$root/existing-file" >"$units/file.path"
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/usr/bin/touch $root/file-fired" >"$units/file.service"
sc start file.path
touch "$root/unrelated"
sleep .2
test ! -e "$root/file-fired"
echo changed >>"$root/existing-file"
wait_for 50 "$root/file-fired"
printf '%s\n' '[Path]' "PathExistsGlob=$root/later/deeper/*.ready" >"$units/glob.path"
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' "ExecStart=/usr/bin/touch $root/glob-fired" >"$units/glob.service"
sc start glob.path
mkdir -p "$root/later/deeper"
touch "$root/later/deeper/a.ready"
wait_for 50 "$root/glob-fired"

# Drop-ins can reset triggers across directive types and install a replacement.
mkdir -p "$units/reset.timer.d" "$units/reset.path.d"
printf '%s\n' '[Timer]' 'OnCalendar=daily' 'OnBootSec=1h' >"$units/reset.timer"
printf '%s\n' '[Timer]' 'OnActiveSec=' 'OnActiveSec=100ms' >"$units/reset.timer.d/override.conf"
printf '%s\n' '[Path]' "PathExists=$root/already-there" >"$units/reset.path"
printf '%s\n' '[Path]' 'DirectoryNotEmpty=' "PathExists=$root/%p.ready" >"$units/reset.path.d/override.conf"
touch "$root/already-there"
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' 'ExecStart=/bin/true' >"$units/reset.service"
sc start reset.timer
wait_state reset.service active
property() {
    local object_path
    object_path=$(busctl --address=unix:path=/run/systemd/private call org.freedesktop.systemd1 \
        /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager GetUnit s "$1" | cut -d'"' -f2)
    busctl --address=unix:path=/run/systemd/private get-property org.freedesktop.systemd1 "$object_path" \
        "org.freedesktop.systemd1.$2" "$3"
}
test "$(property reset.timer Timer TimersCalendar)" = 'a(sst) 0'
[[ $(property reset.timer Timer TimersMonotonic) == 'a(stt) 1 '* ]]
sc stop reset.timer reset.service
sc start reset.path
test "$(property reset.path Path Paths)" = "a(ss) 1 \"PathExists\" \"$root/reset.ready\""
test "$(sc show reset.service -p ActiveState --value)" = inactive
touch "$root/reset.ready"
wait_state reset.service active

# PathModified must fire on a write while the writer still holds the file open.
touch "$root/open-file"
printf '%s\n' '[Path]' "PathModified=$root/open-file" >"$units/write.path"
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' 'ExecStart=/bin/true' >"$units/write.service"
sc start write.path
test "$(sc show write.service -p ActiveState --value)" = inactive
exec 3>>"$root/open-file"
echo modified >&3
wait_state write.service active
exec 3>&-

# With no future elapses, RemainAfterElapse=no releases the one-shot timer.
printf '%s\n' '[Timer]' 'OnActiveSec=100ms' 'AccuracySec=1ms' 'RemainAfterElapse=no' >"$units/once.timer"
printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/usr/bin/touch $root/once-fired" >"$units/once.service"
sc start once.timer
wait_for 50 "$root/once-fired"
wait_state once.timer inactive

echo "m5-timer-path OK"
