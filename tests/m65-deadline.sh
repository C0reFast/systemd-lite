#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' TimeoutStartSec=300ms TimeoutStopSec=infinity 'ExecStart=/bin/sleep 60' \
    "ExecStop=/bin/sh -c 'touch /tmp/begin; sleep 2; touch /tmp/finished'" >slow.service
boot
sc start slow
sleep .6
sc stop --no-block slow
for _ in {1..80}; do [[ -f /tmp/begin ]] && break; sleep .05; done
[[ -f /tmp/begin ]]
kill -KILL "$mgr"
wait "$mgr" || :
boot
for _ in {1..100}; do
    [[ $(sc show slow -p ActiveState --value) == inactive ]] && break
    sleep .05
done
[[ -f /tmp/finished && $(sc show slow -p Result --value) == success ]]
[[ $(sc show slow -p ActiveState --value) == inactive ]]
idle
