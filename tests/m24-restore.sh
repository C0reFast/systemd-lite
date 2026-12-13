#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
printf '%s\n' '[Service]' Type=oneshot 'ExecStart=/bin/sh -c "exit 23"' >failed.service
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 90' >stale.service
printf '%s\n' '[Path]' PathExists=/tmp/trigger >watch.path
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 90' >watch.service
boot
if sc start failed; then exit 1; fi
printf "%s\n" "[Timer]" "OnActiveSec=60s" "Unit=watch.service" >pulse.timer
sc start pulse.timer
next=$(sc show pulse.timer -p NextElapseUSecMonotonic --value)
sc start stale watch.path
old=$(sc show stale -p MainPID --value)
kill -KILL "$mgr"
wait "$mgr" || :
sed -i 's/^boot=.*/boot=invalid/' /run/systemd-lite/stale.service
boot
[[ $(sc show stale -p MainPID --value) == 0 ]]
kill -TERM "$old"
[[ $(sc show failed -p ExecMainStatus --value) == 23 ]]
sc is-active --quiet watch.path
touch /tmp/trigger
for _ in {1..80}; do sc is-active --quiet watch && break; sleep .05; done
sc is-active --quiet watch
rm /tmp/trigger
sc stop watch.path watch.service
idle
sc is-active --quiet pulse.timer
[[ $(sc show pulse.timer -p NextElapseUSecMonotonic --value) == "$next" ]]
printf '%s\n' '[Service]' Type=notify 'ExecStart=/bin/sleep 60' >gate.service
printf '%s\n' '[Unit]' After=gate.service '[Service]' 'ExecStart=/bin/sleep 60' >queued.service
sc start --no-block gate queued
sed -i '2iRequires=watch.service\nAfter=watch.service' queued.service
sc daemon-reload
sc stop gate
idle
sc is-active --quiet queued
sc is-active --quiet watch
