#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR

printf '%s\n' '[Service]' Type=oneshot 'ExecStart=/bin/sh -c "echo hit >>/tmp/hits"' >tick.service
printf '%s\n' '[Timer]' OnUnitActiveSec=3s AccuracySec=1ms >tick.timer
printf '%s\n' '[Service]' 'RuntimeDirectory=review/empty review/replaced review/existing' 'ExecStart=/bin/sleep 120' >dirs.service
mkdir -p /run/review/existing
for policy in no restart yes; do
    printf '%s\n' '[Service]' "RuntimeDirectory=retry-$policy" "RuntimeDirectoryPreserve=$policy" \
        Restart=on-failure RestartSec=60s ExecStart=/bin/false >"retry-$policy.service"
done
boot
sc start dirs
old=$(sc show dirs -p MainPID --value)
mv /run/review/replaced /run/review/old
mkdir /run/review/replaced
sc start tick.timer
sc start tick.service
next=$(sc show tick.timer -p NextElapseUSecMonotonic --value)
kill -KILL "$mgr"
wait "$mgr" || :
boot
[[ $(sc show tick.timer -p NextElapseUSecMonotonic --value) == "$next" ]]
[[ $(sc show dirs -p MainPID --value) == "$old" ]]
sc stop dirs
[[ ! -e /run/review/empty && -d /run/review/replaced && -d /run/review/existing ]]
for policy in no restart yes; do
    sc start "retry-$policy"
    for _ in {1..80}; do
        [[ $(sc show "retry-$policy" -p SubState --value) == auto-restart ]] && break
        sleep .05
    done
    [[ $(sc show "retry-$policy" -p SubState --value) == auto-restart ]]
done
[[ ! -e /run/retry-no && -d /run/retry-restart && -d /run/retry-yes ]]
sc stop retry-no retry-restart retry-yes
[[ ! -e /run/retry-restart && -d /run/retry-yes ]]
for _ in {1..100}; do
    [[ $(wc -l </tmp/hits) -ge 2 ]] && break
    sleep .05
done
[[ $(wc -l </tmp/hits) -ge 2 ]]
sc stop tick.timer
idle
