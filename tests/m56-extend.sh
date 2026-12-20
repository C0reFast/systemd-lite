#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
cat >"$root/extend.py" <<'PYTHON'
import os, socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ['NOTIFY_SOCKET'])
s.send(b'EXTEND_TIMEOUT_USEC=4000000')
time.sleep(1.2)
s.send(b'READY=1')
time.sleep(.1)
s.send(b'EXTEND_TIMEOUT_USEC=3500000')
s.send(b'EXTEND_TIMEOUT_USEC=1')
time.sleep(60)
PYTHON
printf '%s\n' '[Service]' Type=notify TimeoutStartSec=800ms RuntimeMaxSec=800ms \
    "ExecStart=/usr/bin/python3 $root/extend.py" >extend@.service
boot
sc start extend@{1..6}.service
sleep 1.2
[[ $(sc show extend@{1..6}.service -p ActiveState --value | grep -cx active) == 6 ]]
kill -KILL "$mgr"
wait "$mgr" || :
boot
sc is-active --quiet extend@1
for _ in {1..100}; do
    sc is-failed --quiet extend@1 && break
    sleep .05
done
[[ $(sc show extend@1 -p Result --value) == timeout ]]
idle
