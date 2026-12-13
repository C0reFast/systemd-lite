#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
printf '%s\n' '[Socket]' ListenStream=/tmp/limited Accept=yes MaxConnections=1 TriggerLimitIntervalSec=5s TriggerLimitBurst=8 >limited.socket
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 90' >limited@.service
printf '%s\n' '[Service]' ExecStart=/bin/true >fixed.service
printf '%s\n' '[Timer]' OnActiveSec=1h RandomizedDelaySec=1h FixedRandomDelay=yes >fixed.timer
printf '%s\n' '[Path]' PathExists=/tmp/wakeup Unit=fixed.service TriggerLimitBurst=4 >fixed.path
boot
sc start limited.socket fixed.timer fixed.path
prop() { sc show "$1" -p "$2" --value; }
[[ $(prop fixed.path TriggerLimitBurst) == 4 && $(prop limited.socket MaxConnections) == 1 ]]
[[ $(prop limited.socket TriggerLimitBurst) == 8 && $(prop fixed.timer FixedRandomDelay) == yes ]]
next=$(prop fixed.timer NextElapseUSecMonotonic)
sc daemon-reload
[[ $(prop fixed.timer NextElapseUSecMonotonic) == "$next" ]]
python3 - <<'PY'
import socket
for _ in range(2):
    s=socket.socket(socket.AF_UNIX)
    s.connect('/tmp/limited')
    s.close()
PY
for _ in {1..100}; do [[ $(prop limited.socket NRefused) == 1 ]] && break; sleep .05; done
[[ $(prop limited.socket NRefused) == 1 && $(prop limited.socket NConnections) == 1 ]]
sc stop limited@1.service
idle
[[ $(prop limited.socket NConnections) == 0 ]]
sed -i 's/^MaxConnections=1/MaxConnections=3\nMaxConnectionsPerSource=1/' limited.socket
sc daemon-reload
sc restart limited.socket
[[ $(prop limited.socket MaxConnectionsPerSource) == 1 ]]
python3 - <<'PY'
import socket
for _ in range(2):
    s=socket.socket(socket.AF_UNIX)
    s.connect('/tmp/limited')
    s.close()
PY
for _ in {1..100}; do [[ $(prop limited.socket NRefused) == 2 ]] && break; sleep .05; done
[[ $(prop limited.socket NRefused) == 2 && $(prop limited.socket NConnections) == 1 ]]
