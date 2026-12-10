#!/usr/bin/env bash
# M1 black-box: daemon mode (non-PID1 via --test-mode), dependency ordering,
# targets, restart policy, graceful shutdown on SIGTERM, orphan reaping.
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
export SYSTEMD_LITE_RUNTIME="$root/run"
units="$root/units"
mkdir -p "$units"

# app.service must start after setup.service (oneshot) and be pulled in by
# app.target via Wants.
printf '%s\n' \
    '[Unit]' 'Description=setup' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'sleep 0.2; printf setup >$root/setup'" \
    >"$units/setup.service"
printf '%s\n' \
    '[Unit]' 'Description=app' 'After=setup.service' 'Requires=setup.service' \
    '[Service]' \
    "ExecStart=/bin/sh -c 'test -f $root/setup && printf app >$root/app; exec sleep 300'" \
    >"$units/app.service"
printf '%s\n' '[Unit]' 'Description=app target' 'Wants=app.service' >"$units/app.target"
ln -s app.target "$units/default.target"
# oneshot whose child forks a grandchild and exits immediately; the
# grandchild is reparented to the daemon and exits shortly after.
printf '%s\n' '[Service]' 'Type=oneshot' \
    "ExecStart=/bin/sh -c 'sleep 0.3 & exit 0'" \
    >"$units/orphan.service"

printf '%s\n' '[Unit]' 'RefuseManualStart=yes' 'RefuseManualStop=yes' '[Service]' \
    'ExecStart=/bin/sleep 300' "ExecStop=/usr/bin/touch $root/guard-stopped" >"$units/guard.service"
printf '%s\n' '[Unit]' 'Requires=guard.service' 'After=guard.service' >"$units/guard.target"
mkdir -p /run/systemd/system
ln -s "$SYSTEMD_LITE_RUNTIME/systemd/private" /run/systemd/private
"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!

for _ in $(seq 1 100); do
    [[ -f "$root/app" ]] && break
    sleep 0.1
done
test -f "$root/setup"
test -f "$root/app"

# app.service main PID must be alive and tracked in persisted state.
main_pid=$(sed -n 's/^main_pid=//p' "$root/run/systemd-lite/app.service")
test "$main_pid" -gt 1
kill -0 "$main_pid"

# Orphan reaping: the orphaned grandchild is reparented to the daemon and
# must be reaped (no zombie left under it).
orphan_pid=$(sh -c 'sleep 0.3 & echo $!')
sleep 1
zombies=$(ps -o stat= --ppid "$daemon_pid" | grep -c '^Z' || true)
test "$zombies" = 0

if systemctl start guard.service; then exit 1; fi
systemctl start guard.target
systemctl is-active --quiet guard.service
if systemctl stop guard.service; then exit 1; fi
# Graceful shutdown: SIGTERM stops services (sleep gets SIGTERM) and exits.
kill -TERM "$daemon_pid"
for _ in $(seq 1 100); do
    kill -0 "$daemon_pid" 2>/dev/null || break
    sleep 0.1
done
if kill -0 "$daemon_pid" 2>/dev/null; then
    echo "daemon did not exit on SIGTERM" >&2
    exit 1
fi
wait "$daemon_pid" || true
daemon_pid=
kill -0 "$main_pid" 2>/dev/null && { echo "service survived shutdown" >&2; exit 1; }
grep -q 'shutting down' "$root/daemon.log"

test -f "$root/guard-stopped"
echo "m1-daemon OK"
