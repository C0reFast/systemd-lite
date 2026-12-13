#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 120' >owner.service
for name in foreign link fifo valid; do
    printf '%s\n' '[Service]' Type=forking "PIDFile=$root/$name" TimeoutStartSec=600ms ExecStart=/bin/true >"$name.service"
done
echo "ExecStart=/bin/sh -c 'sleep 120 & echo \$! >$root/valid'" >cmd
sed -i '$d' valid.service
cat cmd >>valid.service
boot
sc start owner
owner=$(sc show owner -p MainPID --value)
echo "$owner" >"$root/foreign"
ln -s "$root/foreign" "$root/link"
mkfifo "$root/fifo"
for name in foreign link fifo; do
    if sc start "$name"; then exit 1; fi
    [[ $(sc show "$name" -p Result --value) == timeout ]]
    [[ $(sc show owner -p MainPID --value) == "$owner" ]]
done
sc start valid
pid=$(cat "$root/valid")
[[ $(sc show valid -p MainPID --value) == "$pid" ]]
sc stop valid
[[ ! -e /proc/$pid ]]
idle

# PostgreSQL starts a new session and publishes the PID as the database user.
mkdir /tmp/sl-detached
chown 65534:65534 /tmp/sl-detached
cat >/tmp/detach.py <<'PY'
import os, time
os.setgid(65534)
os.setuid(65534)
if os.fork():
    os._exit(0)
os.setsid()
with open('/tmp/sl-detached/main.pid', 'w') as f:
    print(os.getpid(), file=f)
time.sleep(90)
PY
printf '%s\n' '[Service]' Type=forking PIDFile=/tmp/sl-detached/main.pid TimeoutStartSec=2s \
    'ExecStart=/usr/bin/python3 /tmp/detach.py' >detach.service
sc start detach
[[ $(sc show detach -p MainPID --value) == "$(cat /tmp/sl-detached/main.pid)" ]]
sc stop detach
idle
