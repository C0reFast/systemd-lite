#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
cat >"$root/n.py" <<'PY'
import os, socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ['NOTIFY_SOCKET'])
s.send(b'READY=1')
while not os.path.exists('/tmp/go'):
    time.sleep(.02)
s.send(f'RELOADING=1\nMONOTONIC_USEC={time.monotonic_ns()//1000}'.encode())
time.sleep(60)
PY
printf '%s\n' '[Service]' Type=notify TimeoutStartSec=2s "ExecStart=/usr/bin/python3 $root/n.py" >n.service
printf '%s\n' '[Unit]' Requires=n.service After=n.service '[Service]' 'ExecStart=/bin/sleep 60' >client.service
boot
sc start n
pid=$(sc show n -p MainPID --value)
touch /tmp/go
for _ in {1..60}; do
    [[ $(sc show n -p ActiveState --value) == reloading ]] && break
    sleep .05
done
[[ $(sc show n -p ActiveState --value) == reloading ]]
timeout 1 systemctl start n client
for _ in {1..80}; do
    [[ $(sc show n -p ActiveState --value) == active ]] && break
    sleep .05
done
[[ $(sc show n -p ReloadResult --value) == timeout ]]
[[ $(sc show n -p MainPID --value) == "$pid" ]]
sc stop client n
idle
