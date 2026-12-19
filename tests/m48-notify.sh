#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
cat >"$root/probe.py" <<'PY'
import ctypes, os, socket, struct, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ['NOTIFY_SOCKET'])
s.send(b'READY=1\nSTATUS=ready')
while not os.path.exists('/tmp/go'):
    time.sleep(.01)
lib = ctypes.CDLL(None)
fd = lib.inotify_init1(os.O_NONBLOCK)
assert lib.inotify_add_watch(fd, b'/run/systemd-lite', 0x80 | 0x100) >= 0
s.send(b'UNKNOWN=1\n' * 20 + b'STATUS=ready')
s.send(b'STATUS=first\nSTATUS=last')
# A barrier confirms that all earlier datagrams were processed.
r, w = os.pipe()
s.sendmsg([b'BARRIER=1'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, struct.pack('i', w))])
os.close(w)
assert os.read(r, 1) == b''
events = os.read(fd, 65536)
count = 0
while events:
    wd, mask, cookie, n = struct.unpack_from('iIII', events)
    if mask & 128 and events[16:16+n].rstrip(b'\0') == b'probe.service':
        count += 1
    events = events[16+n:]
with open('/tmp/count', 'w') as f:
    print(count, file=f)
time.sleep(60)
PY
printf '%s\n' '[Service]' Type=notify "ExecStart=/usr/bin/python3 $root/probe.py" >probe.service
boot
sc start probe
touch /tmp/go
for _ in {1..100}; do [[ -s /tmp/count ]] && break; sleep .05; done
[[ $(sc show probe -p StatusText --value) == last ]]
grep -Fx status=last /run/systemd-lite/probe.service
echo "Snapshot writes: $(cat /tmp/count)"
[[ $(cat /tmp/count) == 1 ]]
sc stop probe
idle
