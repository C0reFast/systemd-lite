#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
cat >log@.socket <<'UNIT'
[Socket]
ListenDatagram=/run/log-%i
PassCredentials=yes
Symlinks=/run/reset
Symlinks=
Symlinks=/dev/log /run/links/%i /run/existing
RemoveOnStop=yes
UNIT
echo keep >/run/existing
printf '%s\n' '[Service]' 'Type=oneshot' 'ExecStart=/usr/bin/python3 /tmp/recv.py' >log@.service
cat >/tmp/recv.py <<'PY'
import socket, struct
s = socket.socket(fileno=3)
data, control, _, _ = s.recvmsg(128, 128)
for level, kind, value in control:
    if level == socket.SOL_SOCKET and kind == socket.SCM_CREDENTIALS:
        assert int(data) == struct.unpack('3i', value)[0]
        open('/tmp/received', 'w').close()
PY
cp log@.socket many.socket
echo ListenStream=/run/other >>many.socket
cp log@.service many.service
boot
sc start log@one.socket
[[ $(readlink /dev/log) == /run/log-one && -S /run/links/one && ! -L /run/reset ]]
[[ $(sc show log@one.socket -p Symlinks --value) == *'/run/links/one'* ]]
[[ $(sc show log@one.socket -p PassCredentials --value) == yes ]]
python3 -c "import os,socket;socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM).sendto(str(os.getpid()).encode(),'/dev/log')"
for _ in {1..100}; do [[ -f /tmp/received ]] && break; sleep .05; done
test -f /tmp/received
idle
ln -sfn /run/replacement /run/links/one
sed -i 's|/dev/log|/run/new|' log@.socket
sc daemon-reload
sc stop log@one.socket
[[ ! -L /dev/log && $(readlink /run/links/one) == /run/replacement && $(cat /run/existing) == keep ]]
[[ $(sc show many.socket -p LoadState --value) == bad-setting ]]
