#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Unit]' AllowIsolate=yes >alone.target
printf '%s\n' '[Service]' Type=notify 'ExecStart=/bin/sleep 120' >gate.service
printf '%s\n' '[Unit]' After=gate.service '[Service]' ExecStart=/bin/touch\ /tmp/unwanted >blocked.service
printf '%s\n' '[Unit]' StartLimitIntervalSec=60 StartLimitBurst=1 '[Service]' Type=oneshot ExecStart=/bin/true >once.service
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 120' 'ExecStop=/bin/sh -c "echo base >>/tmp/order"' >base.service
printf '%s\n' '[Unit]' After=base.service '[Service]' 'ExecStart=/bin/sleep 120' \
    'ExecStopPost=/bin/sh -c "sleep .2; echo child >>/tmp/order"' >child.service
boot
sc start --no-block gate
sc start --no-block blocked
[[ $(bc ListJobs) == *blocked.service* ]]
sc isolate alone.target
idle
[[ ! -e /tmp/unwanted ]]
sc start once
kill -KILL "$mgr"
wait "$mgr" || :
boot
if sc start once; then exit 1; fi
[[ $(sc show once -p Result --value) == start-limit-hit ]]
sc reset-failed once
sc start once
sc start base child
kill -TERM "$mgr"
wait "$mgr"
trap - EXIT
[[ $(cat /tmp/order) == $'child\nbase' ]]
