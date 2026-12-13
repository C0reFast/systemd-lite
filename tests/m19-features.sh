#!/usr/bin/env bash
# Installation, output, runtime directories, socket instances and transient timers.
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
    "$binary" --test-mode --unit-path="$root/etc" --unit-path="$PWD" >>"$root/log" 2>&1 &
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
mkdir "$root/etc"
unit basic.target '[Unit]' Description=basic
unit demo.service '[Service]' Type=oneshot ExecStart=/bin/true '[Install]' WantedBy=basic.target
unit output.service '[Service]' Type=oneshot RuntimeDirectory=sl-example RuntimeDirectoryMode=0750 \
    StandardOutput=append:/tmp/stdout StandardError=file:/tmp/stderr \
    'ExecStart=/bin/sh -c "test -d /run/sl-example && echo hello; echo error >&2"'
unit pipe.socket '[Socket]' ListenFIFO=/run/pipe SocketMode=0600 RemoveOnStop=yes
unit pipe.service '[Service]' Type=oneshot 'ExecStart=/bin/sh -c "head -n1 <&3 >/tmp/fifo"'
unit stream.socket '[Socket]' ListenStream=/run/stream Accept=yes SocketUser=nobody SocketGroup=root SocketMode=0660
unit stream@.service '[Service]' Type=oneshot 'ExecStart=/bin/sh -c "echo %i >&3"'
unit connection.socket '[Socket]' ListenStream=/run/connection Accept=yes
unit connection@.service '[Service]' Type=oneshot StandardInput=socket StandardOutput=socket ExecStart=/bin/echo
boot
trap cleanup EXIT
touch "$root/etc/local.service"
fails bc MaskUnitFiles asbb 2 demo.service local.service false true
test ! -L "$root/etc/demo.service"
test -f "$root/etc/local.service"
sc mask demo.service
test "$(readlink "$root/etc/demo.service")" = /dev/null
fails sc start demo.service
sc unmask demo.service
sc enable demo.service
sc reenable demo.service
test -L "$root/etc/basic.target.wants/demo.service"
sc set-default basic.target
[[ $(sc get-default) == basic.target ]]
sc start output.service
sc start output.service
[[ $(wc -l </tmp/stdout) == 2 ]]
[[ $(prop output.service StandardOutput) == append ]]
[[ $(prop output.service RuntimeDirectory) == sl-example ]]
grep -qx error /tmp/stderr
test ! -d /run/sl-example
sc start pipe.socket
test -p /run/pipe
echo fifo >/run/pipe
for _ in {1..80}; do [[ -s /tmp/fifo ]] && break; sleep .05; done
grep -qx fifo /tmp/fifo
sc stop pipe.socket
test ! -e /run/pipe
sc start stream.socket connection.socket
[[ $(stat -c %U:%G:%a /run/stream) == nobody:root:660 ]]
python3 - <<'PY'
import socket
def receive(path):
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(4)
        client.connect(path)
        return client.recv(256)
a, b = receive("/run/stream"), receive("/run/stream")
assert a.strip() and b.strip() and a != b, (a,b)
assert receive("/run/connection") == b"\n"
PY
systemd-run --unit=delayed --on-active=2s /usr/bin/touch /tmp/delayed
test ! -e /tmp/delayed
for _ in {1..100}; do [[ -e /tmp/delayed ]] && break; sleep .05; done
test -e /tmp/delayed
systemd-run --unit=daily --on-calendar=daily /usr/bin/touch /tmp/daily
test ! -e /tmp/daily
[[ $(state daily.timer) == active ]]
sc stop daily.timer
