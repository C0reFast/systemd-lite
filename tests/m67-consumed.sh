#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' "ExecStart=/bin/sh -c 'echo hit >>/tmp/hits; exec sleep 60'" >busy.service
printf '%s\n' '[Timer]' OnActiveSec=200ms AccuracySec=1ms >busy.timer
boot
sc start busy.service
sc start busy.timer
for _ in {1..80}; do
    [[ $(sc show busy.timer -p SubState --value) == running ]] && break
    sleep .05
done
sc stop busy.service
[[ $(sc show busy.timer -p SubState --value) == elapsed ]]
kill -KILL "$mgr"
wait "$mgr" || :
boot
sleep .6
[[ $(wc -l </tmp/hits) == 1 ]]
[[ $(sc show busy.timer -p SubState --value) == elapsed ]]
sc restart busy.timer
for _ in {1..80}; do [[ $(wc -l </tmp/hits) == 2 ]] && break; sleep .05; done
[[ $(wc -l </tmp/hits) == 2 ]]
sc stop busy.timer busy.service
idle
