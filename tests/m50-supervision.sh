#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
cat >"$root/watch.py" <<'PY'
import os, socket, sys, time
assert int(os.environ['WATCHDOG_PID']) == os.getpid()
assert int(os.environ['WATCHDOG_USEC']) == 800000
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ['NOTIFY_SOCKET'])
s.send(b'READY=1')
# Only the first recovery attempt should miss its heartbeat.
recover = 'recover' in sys.argv
if recover and not os.path.exists('/tmp/attempted'):
    open('/tmp/attempted', 'w').close()
    time.sleep(60)
while recover or not os.path.exists('/tmp/stall'):
    s.send(b'WATCHDOG=1')
    time.sleep(.1)
time.sleep(60)
PY
printf '%s\n' '[Service]' Type=notify WatchdogSec=800ms TimeoutStartSec=4s LimitCORE=0 \
    "ExecStart=/usr/bin/python3 $root/watch.py" >watch.service
printf '%s\n' '[Service]' Type=notify WatchdogSec=800ms Restart=on-watchdog RestartSec=100ms LimitCORE=0 \
    "ExecStart=/usr/bin/python3 $root/watch.py recover" >recover.service
printf '%s\n' '[Service]' RuntimeMaxSec=400ms 'ExecStart=/bin/sleep 60' >short.service
printf '%s\n' '[Service]' Restart=on-failure RestartSec=200ms RestartSteps=2 RestartMaxDelaySec=800ms \
    ExecStart=/bin/false >retry.service
printf '%s\n' '[Service]' Type=notify 'ExecStart=/bin/sleep 60' >gate.service
printf '%s\n' '[Unit]' After=gate.service JobTimeoutSec=300ms '[Service]' ExecStart=/bin/touch\ /tmp/unwanted >waiting.service
boot
prop() { sc show "$1" -p "$2" --value; }
sc start watch
sleep 1.2
sc is-active --quiet watch
[[ $(prop watch WatchdogTimestampMonotonic) -gt 0 ]]
touch /tmp/stall
sc start recover short retry
sc start --no-block gate
if timeout 4 systemctl start waiting; then exit 1; else [[ $? != 124 ]]; fi
sc stop gate
for _ in {1..80}; do
    [[ $(prop retry NRestarts) -ge 2 ]] && sc is-failed --quiet watch && break
    sleep .05
done
[[ $(prop watch Result) == watchdog && $(prop watch ExecMainStatus) == 6 ]]
for _ in {1..80}; do
    [[ $(prop recover NRestarts) == 1 ]] && sc is-active --quiet recover && break
    sleep .05
done
sc is-active --quiet recover
sleep 1.2
sc is-active --quiet recover
[[ $(prop recover NRestarts) == 1 ]]
[[ $(prop short Result) == timeout ]]
[[ $(prop retry RestartSteps) == 2 ]]
[[ $(prop retry NRestarts) -ge 2 ]]
[[ $(prop retry RestartUSecNext) == 800ms ]]
sc stop recover retry
idle
[[ ! -e /tmp/unwanted ]]
bc StartTransientUnit 'ssa(sv)a(sa(sv))' pulse.service replace 4 \
    ExecStart 'a(sasb)' 1 /bin/sleep 2 sleep 60 false WatchdogUSec t 400000 WatchdogSignal i 15 LimitCORE t 0 0
for _ in {1..80}; do sc is-failed --quiet pulse && break; sleep .05; done
[[ $(prop pulse Result) == watchdog && $(prop pulse ExecMainStatus) == 15 ]]
