#!/usr/bin/env bash
# M11 black-box: manager restart semantics (bug 6).
# - Socket units must re-bind their listening fds after a manager restart
#   (manager_coldplug): a restored "active (listening)" socket without fds
#   accepts connections into a dead backlog and never activates its service.
# - A state file claiming a running service whose pid is gone (or recycled by
#   an unrelated process) must not report active; the start job runs again.
# - An explicit stop must signal a hanging ExecStartPre= control process
#   instead of waiting for it to finish on its own.
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    for p in "${daemon_pid:-}" "${foreign_pid:-}"; do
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
wait_state() { local i; for i in $(seq 1 100); do sc show "$1" -p ActiveState 2>/dev/null | grep -q "ActiveState=$2" && return 0; sleep 0.1; done; echo "timed out: $1 -> $2" >&2; sc show "$1" -p ActiveState -p SubState -p Result >&2; return 1; }
wait_file() { local i; for i in $(seq 1 100); do [[ -s "$1" ]] && return 0; sleep 0.1; done; echo "timed out: $1" >&2; return 1; }

printf '%s\n' '[Socket]' "ListenStream=$root/bus" >"$units/demo.socket"
printf '%s\n' '[Service]' 'Type=notify' 'NotifyAccess=all' 'TimeoutStartSec=5' \
    "ExecStart=/bin/sh -c 'echo \"\$LISTEN_FDS\" >>$root/fds; systemd-notify --ready; exec sleep 300'" \
    >"$units/demo.service"
# A service whose ExecStartPre= hangs forever: stop must not wait for it.
printf '%s\n' '[Service]' 'TimeoutStartSec=30' 'TimeoutStopSec=3' \
    "ExecStartPre=/bin/sh -c 'echo pre >$root/pre.ran; exec sleep 300'" \
    'ExecStart=/bin/sleep 300' \
    >"$units/hang.service"
printf '%s\n' '[Unit]' 'Wants=demo.socket' >"$units/default.target"

start_manager() {
    "$binary" --test-mode --unit-path="$units" >>"$root/daemon.log" 2>&1 &
    daemon_pid=$!
    local i
    # SIGKILL can leave a socket inode behind until the new manager binds.
    for i in $(seq 1 100); do
        if timeout 1 busctl --address=unix:path=/run/systemd/private call \
                org.freedesktop.systemd1 /org/freedesktop/systemd1 \
                org.freedesktop.systemd1.Manager ListJobs >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
    done
    echo 'Manager private bus did not become ready' >&2
    cat "$root/daemon.log" >&2
    return 1
}
stop_manager() {
    kill -TERM "$daemon_pid" 2>/dev/null || true
    local i
    for i in $(seq 1 100); do kill -0 "$daemon_pid" 2>/dev/null || break; sleep 0.1; done
    kill -KILL "$daemon_pid" 2>/dev/null || true
    wait "$daemon_pid" 2>/dev/null || true
    daemon_pid=
}
connect_bus() {
    python3 -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(sys.argv[1]); s.close()' "$root/bus"
}

# --- boot 1: socket activation works ----------------------------------------
start_manager
wait_state demo.socket active
connect_bus
wait_file "$root/fds"
test "$(cat "$root/fds")" = 1
wait_state demo.service active

# --- restart 1: graceful stop, then coldplug with the same /run -------------
stop_manager
start_manager
wait_state demo.socket active
# The service was stopped by the shutdown; the socket must be listening with
# real fds again, and a connection must activate the service with LISTEN_FDS.
sc show demo.socket -p SubState | grep -q 'SubState=listening'
: >"$root/fds"
connect_bus
wait_file "$root/fds"
test "$(cat "$root/fds")" = 1
wait_state demo.service active

# --- restart 2: manager SIGKILLed, service survives (adoption) --------------
svc_pid=$(sc show demo.service -p MainPID --value)
socket_id=$(stat -c '%d:%i' "$root/bus")
kill -KILL "$daemon_pid"; wait "$daemon_pid" 2>/dev/null || true; daemon_pid=
start_manager
wait_state demo.socket active
# The surviving daemon is adopted (pid + starttime verified), the socket
# stays quiet while the service owns the queue.
sc show demo.service -p ActiveState | grep -q 'ActiveState=active'
test "$(sc show demo.service -p MainPID --value)" = "$svc_pid"
sc show demo.socket -p SubState | grep -q 'SubState=running'

# Keep the original listening queue reachable during adoption. Once the
# surviving service exits, the manager must listen and activate again.
test "$(stat -c '%d:%i' "$root/bus")" = "$socket_id"
timeout 8 systemctl stop demo.service
sc show demo.socket -p SubState | grep -q 'SubState=listening'
: >"$root/fds"
connect_bus
wait_file "$root/fds"
test "$(cat "$root/fds")" = 1
wait_state demo.service active
svc_pid=$(sc show demo.service -p MainPID --value)

# --- restart 3: stale state with a recycled pid must not fake active --------
stop_manager
kill -KILL "$svc_pid" 2>/dev/null || true
# An unrelated process now occupies the recorded pid slot; write a state file
# claiming the service is running with that pid (no starttime recorded).
sleep 300 & foreign_pid=$!
printf 'active=active\nsub=running\nresult=success\nmain_pid=%s\nmain_starttime=999999999999\nstart_ts=0\nexit_ts=0\nactive_ts=0\ninactive_ts=0\nn_restarts=0\nstatus=\n' \
    "$foreign_pid" >/run/systemd-lite/demo.service
start_manager
wait_state demo.socket active
# The first connect can land in the instant between bind() and the epoll
# registration becoming effective; the backlog keeps it pending, so retry
# until the activation actually happens (a real client reconnects too).
for _ in $(seq 1 50); do
    connect_bus
    sc show demo.service -p ActiveState | grep -q 'ActiveState=active' && break
    sleep 0.1
done
# starttime mismatch: the foreign process is NOT adopted as the service. The
# socket start re-triggers activation; a fresh daemon owns the queue (its pid
# may legitimately reuse the dead daemon's number, so assert on the recorded
# starttime instead: it must differ from the fabricated one).
wait_state demo.service active
new_pid=$(sc show demo.service -p MainPID --value)
grep -q '^main_starttime=' /run/systemd-lite/demo.service
test "$(grep '^main_starttime=' /run/systemd-lite/demo.service | cut -d= -f2)" != 999999999999
# The adopted process must be the manager's own child, not the foreign one.
test "$(awk '{print $4}' "/proc/$new_pid/stat")" = "$daemon_pid"
sc show demo.socket -p SubState | grep -q 'SubState=running'
kill -KILL "$foreign_pid" 2>/dev/null || true; foreign_pid=

# --- stop must kill a hanging ExecStartPre= ---------------------------------
# The start is asynchronous: ExecStartPre= never finishes on its own, so a
# synchronous `systemctl start` would block until TimeoutStartSec.
sc start hang.service &
hang_start_pid=$!
wait_file "$root/pre.ran"
sc show hang.service -p ActiveState | grep -q 'ActiveState=activating'
sc stop hang.service
wait_state hang.service inactive
wait "$hang_start_pid" 2>/dev/null || true

# --- a second manager for the same scope must refuse to start --------------
"$binary" --test-mode --unit-path="$units" >"$root/second.log" 2>&1 &
second_pid=$!
wait "$second_pid" 2>/dev/null && { echo "second manager must fail" >&2; exit 1; }
grep -q 'Another manager already runs' "$root/second.log"
# The first manager still owns the private socket and answers.
sc show demo.socket -p ActiveState | grep -q 'ActiveState=active'

stop_manager
echo "m11-restart: OK"
