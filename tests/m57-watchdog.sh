#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' WatchdogSec=60s LimitCORE=0 'ExecStart=/bin/sleep 60' >watch.service
boot
sc start watch
pid=$(sc show watch -p MainPID --value)
sed -i 's/60s/0/' watch.service
sc daemon-reload
sleep 1.6
sed -i 's/WatchdogSec=0/WatchdogSec=1200ms/' watch.service
sc daemon-reload
sleep .25
[[ $(sc show watch -p MainPID --value) == "$pid" ]]
stamp=$(sc show watch -p WatchdogTimestampMonotonic --value)
sc daemon-reload
[[ $(sc show watch -p WatchdogTimestampMonotonic --value) == "$stamp" ]]
kill -KILL "$mgr"
wait "$mgr" || :
boot
[[ $(sc show watch -p MainPID --value) == "$pid" ]]
for _ in {1..80}; do
    sc is-failed --quiet watch && break
    sleep .05
done
[[ $(sc show watch -p Result --value) == watchdog ]]
