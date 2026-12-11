#!/usr/bin/env bash
# M7 black-box: cold-boot socket activation with multiple sockets bound to one
# service via Service= and Sockets=, mirroring the distro systemd-journald
# topology (journal.socket + journal-dev-log.socket). The service must inherit
# ALL listening fds at boot, before any traffic arrives.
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
mkdir -p "$units" "$root/journal"

printf '%s\n' '[Socket]' \
    "ListenDatagram=$root/obsolete-dgram" \
    "ListenStream=$root/obsolete-stream" \
    'ListenFIFO=' \
    "ListenDatagram=$root/journal/socket" \
    "ListenStream=$root/journal/stdout" \
    'Service=demo.service' \
    >"$units/journal.socket"
printf '%s\n' '[Socket]' \
    "ListenDatagram=$root/journal/dev-log" \
    'Service=demo.service' \
    >"$units/journal-dev-log.socket"
printf '%s\n' \
    '[Unit]' 'Description=multi socket notify demo' \
    '[Service]' 'Type=notify' 'NotifyAccess=all' 'TimeoutStartSec=3' \
    'Sockets=journal.socket journal-dev-log.socket' \
    "ExecStart=/bin/sh -c 'echo \"\$LISTEN_FDS\" >$root/fds; systemd-notify --ready; exec sleep 300'" \
    >"$units/demo.service"
# Dependencies are prepended, so the closure loads the LAST Wants= entry
# first. Listing demo.service first makes it load LAST, i.e. sit at the head
# of the manager's unit list and get scanned BEFORE its sockets. This is the
# distro cold-boot order that exposed services starting while their After=
# sockets were still start_requested but INACTIVE.
printf '%s\n' '[Unit]' \
    'Wants=demo.service journal-dev-log.socket journal.socket' \
    >"$units/multi-user.target"
ln -s multi-user.target "$units/default.target"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do
    [[ -S /run/systemd/private ]] && break
    sleep 0.1
done
test -S /run/systemd/private

sc() { systemctl --no-pager --no-ask-password "$@"; }
for _ in $(seq 1 400); do
    [[ -f "$root/fds" ]] && break
    sleep 0.1
done
test -f "$root/fds" || { cat "$root/daemon.log" >&2; exit 1; }
# 2 fds from journal.socket + 1 from journal-dev-log.socket, all at boot.
test "$(cat "$root/fds")" = 3 || {
    echo "expected LISTEN_FDS=3, got $(cat "$root/fds")" >&2
    sc show demo.service journal.socket journal-dev-log.socket -p ActiveState -p SubState >&2
    exit 1
}
test ! -e "$root/obsolete-dgram"
test ! -e "$root/obsolete-stream"
# READY=1 is asynchronous: the fds file appears before the notify datagram
# is dispatched, so wait for the state instead of sampling it once.
for _ in $(seq 1 100); do
    sc show demo.service -p ActiveState | grep -q 'ActiveState=active' && break
    sleep 0.1
done
sc show demo.service -p ActiveState | grep -q 'ActiveState=active'

# Every socket path must still be bound by the manager after the service is
# running: a datagram client must not get ECONNREFUSED.
python3 - "$root/journal/dev-log" <<'EOF'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.sendto(b"probe", sys.argv[1])
EOF

# Regression: READY=1 is dispatched before the exec-HUP source; the latter
# must not re-arm the start timeout of an already-running notify service.
# With TimeoutStartSec=3 the old code SIGKILLed the daemon ~3s after a
# successful start (distro cold boot killed journald/dbus at 90s).
sleep 6
sc show demo.service -p ActiveState -p SubState | grep -q 'ActiveState=active' || {
    echo "notify service was killed after READY=1" >&2
    sc show demo.service -p ActiveState -p SubState -p Result >&2
    cat "$root/daemon.log" >&2
    exit 1
}

echo "m7-socket-boot OK"
