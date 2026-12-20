#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
for policy in always on-failure no; do
    printf '%s\n' '[Service]' "Restart=$policy" RestartSec=100ms 'ExecStart=/bin/sleep 60' >"$policy.service"
done
printf '%s\n' '[Unit]' StartLimitBurst=1 StartLimitIntervalSec=1min '[Service]' Restart=always RestartSec=100ms \
    'ExecStart=/bin/sleep 60' >limited.service
boot
sc start always on-failure no limited
pids=$(sc show always on-failure no limited -p MainPID --value)
kill -KILL "$mgr"
wait "$mgr" || :
for pid in $pids; do
    (( pid > 1 ))
    kill -KILL "$pid"
done
sleep .2
boot
for _ in {1..80}; do
    [[ $(sc show always on-failure -p ActiveState --value | grep -cx active) == 2 ]] &&
        sc is-failed --quiet limited && break
    sleep .05
done
[[ $(sc show always on-failure -p ActiveState --value | grep -cx active) == 2 ]]
[[ $(sc show limited -p Result --value) == start-limit-hit ]]
[[ $(sc show no -p MainPID --value) == 0 ]]
sc stop always on-failure
idle
