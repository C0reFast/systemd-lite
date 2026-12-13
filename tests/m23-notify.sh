#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
cat >"$root/notify.py" <<'PY'
import os, socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ['NOTIFY_SOCKET'])
if sys.argv[1] == 'extend':
    s.send(b'EXTEND_TIMEOUT_USEC=4000000')
    s.send(b'EXTEND_TIMEOUT_USEC=10')
    time.sleep(1.5)
    s.send(b'READY=1')
else:
    child = os.fork()
    if child:
        with open('/tmp/newpid','w') as f:
            print(child,file=f)
        s.send(f'MAINPID={child}\nSTATUS=handed-over\nREADY=1'.encode())
        time.sleep(.3)
        sys.exit(0)
time.sleep(60)
PY
for name in extend handoff; do
    printf '%s\n' '[Service]' Type=notify TimeoutStartSec=1s "ExecStart=/usr/bin/python3 $root/notify.py $name" >"$name.service"
done
boot
sc start extend
sc stop extend
sc start handoff
sleep .5
[[ $(sc show handoff -p MainPID --value) == "$(cat /tmp/newpid)" ]]
[[ $(sc show handoff -p StatusText --value) == handed-over ]]
sc stop handoff
idle
cat >"$root/reload.py" <<'PY'
import os, signal, socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ['NOTIFY_SOCKET'])
def reload(*_):
    s.send(f'RELOADING=1\nMONOTONIC_USEC={time.monotonic_ns()//1000}'.encode())
    s.send(b'READY=1\nSTATUS=reloaded')
signal.signal(signal.SIGUSR1, reload)
s.send(b'READY=1')
while True:
    signal.pause()
PY
printf '%s\n' '[Service]' Type=notify-reload ReloadSignal=SIGUSR1 TimeoutStartSec=2s "ExecStart=/usr/bin/python3 $root/reload.py" >reload.service
sc start reload
sc reload reload
[[ $(sc show reload -p StatusText --value) == reloaded ]]
sc stop reload
