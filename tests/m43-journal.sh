#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
boot
test -S /run/systemd/journal/socket
cat >systemd-journald.socket <<'UNIT'
[Socket]
ListenDatagram=/run/systemd/journal/socket
ListenStream=/run/systemd/journal/stdout
SocketMode=0666
UNIT
printf '%s\n' '[Service]' Type=oneshot 'ExecStart=/usr/bin/python3 /tmp/read.py' >systemd-journald.service
cat >/tmp/read.py <<'PY'
import os, socket
assert os.environ["LISTEN_FDS"] == "2"
for fd in (3, 4):
    s = socket.socket(fileno=fd)
    if s.type == socket.SOCK_DGRAM:
        open('/tmp/result', 'wb').write(s.recv(128))
PY
sc daemon-reload
for n in 1 2; do
    sc start systemd-journald.socket
    sc is-active --quiet systemd-journald.socket
    python3 -c "import socket; socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM).sendto(b'$n', '/run/systemd/journal/socket')"
    for _ in {1..100}; do [[ $(cat /tmp/result 2>/dev/null) == "$n" ]] && break; sleep .05; done
    [[ $(cat /tmp/result) == "$n" ]]
    idle
    if (( n == 1 )); then
        kill -KILL "$mgr"
        wait "$mgr" || :
        boot
    fi
done
