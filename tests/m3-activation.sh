#!/usr/bin/env bash
# M3 black-box: socket activation (LISTEN_FDS/LISTEN_PID), sd_notify via the
# real systemd-notify client, and target transactions. Runs inside a
# disposable container.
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
sc() { systemctl --no-pager --no-ask-password "$@"; }
wait_for() { # wait_for <timeout-decis> <file>
    local i
    for i in $(seq 1 "$1"); do
        [[ -e "$2" ]] && return 0
        sleep 0.1
    done
    echo "timed out waiting for $2" >&2
    return 1
}
wait_state() { # wait_state <unit> <state>
    local i
    for i in $(seq 1 100); do
        sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0
        sleep 0.1
    done
    echo "timed out waiting for $1 to become $2" >&2
    sc show "$1" -p ActiveState -p SubState >&2
    return 1
}

# --- socket activation ------------------------------------------------------
# echo.socket listens on a TCP port; echo.service is NOT started at boot.
# The first connection must trigger the service, which receives the listening
# socket via LISTEN_FDS/LISTEN_PID. The server keeps running after serving one
# connection so the service stays active (Type=simple semantics).
printf '%s\n' '[Socket]' 'ListenStream=127.0.0.1:4711' 'Accept=no' \
    >"$units/echo.socket"
printf '%s\n' \
    '[Unit]' 'Description=socket activated echo' \
    '[Service]' 'Type=simple' \
    "ExecStart=/bin/sh -c 'test \"\$LISTEN_PID\" = \$\$; test \"\$LISTEN_FDS\" -ge 1; exec $root/echo-server'" \
    >"$units/echo.service"
cat >"$root/echo-server" <<EOF
#!/usr/bin/python3
import socket
s = socket.socket(fileno=3)  # SD_LISTEN_FDS_START
while True:
    conn, _ = s.accept()
    conn.sendall(b"hello-from-activated\n")
    conn.close()
    open("$root/served", "w").write("served")
EOF
chmod +x "$root/echo-server"

cat >"$root/check-fds.py" <<'EOF'
import os, socket, sys
count = int(sys.argv[1])
assert int(os.environ["LISTEN_FDS"]) == count
assert os.environ["LISTEN_FDNAMES"].split(":") == [f"many{count}.socket"] * count
paths = {socket.socket(fileno=fd).getsockname() for fd in range(3, 3 + count)}
assert paths == {f"{sys.argv[2]}/s{count}-{i}" for i in range(count)}
EOF
for count in 2 17; do
    {
        echo '[Socket]'
        for ((i=0; i<count; i++)); do echo "ListenStream=$root/s$count-$i"; done
    } >"$units/many$count.socket"
    printf '%s\n' '[Service]' 'Type=oneshot' "ExecStart=/usr/bin/python3 $root/check-fds.py $count $root" >"$units/many$count.service"
done

# --- notify service ---------------------------------------------------------
printf '%s\n' \
    '[Unit]' 'Description=notify demo' \
    '[Service]' 'Type=notify' 'NotifyAccess=all' 'TimeoutStartSec=10' \
    "ExecStart=/bin/sh -c 'systemd-notify --ready --status=\"warming up\"; exec sleep 300'" \
    >"$units/notify.service"

# --- target transaction -----------------------------------------------------
printf '%s\n' '[Unit]' 'Description=first' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'sleep 0.2; printf 1 >$root/first'" >"$units/first.service"
printf '%s\n' '[Unit]' 'Description=second' 'After=first.service' 'Requires=first.service' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'test -f $root/first && printf 2 >$root/second'" >"$units/second.service"
printf '%s\n' '[Unit]' 'Wants=first.service second.service echo.socket' \
    >"$units/multi-user.target"
ln -s multi-user.target "$units/default.target"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do
    [[ -S /run/systemd/private && -S /run/systemd/notify ]] && break
    sleep 0.1
done
test -S /run/systemd/private
test -S /run/systemd/notify

# Target transaction: both services active, ordering respected.
wait_for 100 "$root/second"
sc show first.service -p ActiveState | grep -q 'ActiveState=active'
sc show second.service -p ActiveState | grep -q 'ActiveState=active'
sc show multi-user.target -p ActiveState | grep -q 'ActiveState=active'

# Socket unit is listening but the service is not started yet.
sc show echo.socket -p ActiveState | grep -q 'ActiveState=active'
sc show echo.service -p ActiveState | grep -q 'ActiveState=inactive'
sc show echo.socket -p Listen | grep -q 'Stream'

echo "ListenStream=$root/additional" >>"$units/echo.socket"
sc daemon-reload
grep -F "echo.socket: restart required" "$root/daemon.log"
sc show echo.socket -p Listen | grep -F "$root/additional"
test ! -S "$root/additional"
# First connection triggers echo.service and is served on the passed fd.
answer=$(python3 -c '
import socket
c = socket.create_connection(("127.0.0.1", 4711), timeout=10)
print(c.recv(100).decode().strip())
c.close()')
test "$answer" = hello-from-activated
wait_for 100 "$root/served"
wait_state echo.service active

# sd_notify: READY=1 activates the notify service, STATUS= is exposed.
sc start notify.service
wait_state notify.service active
sc show notify.service -p SubState | grep -q 'SubState=running'
sc show notify.service -p StatusText | grep -q 'warming up'
main_pid=$(sc show notify.service -p MainPID --value)
test "$main_pid" -gt 1

# STOPPING=1 from the service itself (sent by its own shell wrapper via
# MAINPID= handoff) starts the stop timeout without a second SIGTERM;
# the explicit stop afterwards must still succeed.
sc stop notify.service
wait_state notify.service inactive

# Stopping the socket closes the listener; the port is free again.
sc stop echo.service
sc stop echo.socket
wait_state echo.socket inactive
if python3 -c 'import socket; socket.create_connection(("127.0.0.1", 4711), timeout=1)' 2>/dev/null; then
    echo "listener still open after stop" >&2
    exit 1
fi

sc start echo.socket
test -S "$root/additional"
sc stop echo.socket

for count in 2 17; do
    sc start "many$count.socket"
    sc start "many$count.service"
done
printf '%s\n' '[Socket]' "ListenStream=$root/occupied" >"$units/occupied.socket"
printf '%s\n' '[Service]' 'ExecStart=/bin/true' >"$units/occupied.service"
echo keep >"$root/occupied"
if sc start occupied.socket; then exit 1; fi
test "$(cat "$root/occupied")" = keep
rm "$root/occupied"
python3 - "$root/occupied" <<'PYTHON' &
import socket, sys
with socket.socket(socket.AF_UNIX) as listener:
    listener.bind(sys.argv[1])
    listener.listen()
    conn, _ = listener.accept()
    conn.sendall(b'original')
PYTHON
listener=$!
wait_for 50 "$root/occupied"
if sc start occupied.socket; then exit 1; fi
python3 - "$root/occupied" <<'PYTHON'
import socket, sys
with socket.socket(socket.AF_UNIX) as client:
    client.settimeout(2)
    client.connect(sys.argv[1])
    assert client.recv(8) == b'original'
PYTHON
wait "$listener"
sc start occupied.socket
wait_state occupied.socket active
echo "m3-activation OK"
