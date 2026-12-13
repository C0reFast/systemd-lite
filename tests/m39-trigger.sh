#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Path]' PathExists=/tmp/again TriggerLimitIntervalSec=30 TriggerLimitBurst=2 >repeat.path
printf '%s\n' '[Service]' Type=oneshot 'ExecStart=/bin/sh -c "echo hit >>/tmp/hits"' >repeat.service
boot
bc StartTransientUnit 'ssa(sv)a(sa(sv))' limit.socket replace 5 Listen 'a(ss)' 1 Stream /tmp/limit \
    MaxConnections u 3 MaxConnectionsPerSource u 2 TriggerLimitBurst u 1 TriggerLimitIntervalUSec t 60000000 \
    1 limit.service 1 ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false
idle
[[ $(sc show limit.socket -p MaxConnections --value) == 3 ]]
[[ $(sc show limit.socket -p MaxConnectionsPerSource --value) == 2 ]]
python3 -c 'import socket; s=socket.socket(socket.AF_UNIX); s.connect("/tmp/limit")'
touch /tmp/again
sc start repeat.path
for unit in repeat.path limit.socket; do
    for _ in {1..80}; do sc is-failed --quiet "$unit" && break; sleep .05; done
    [[ $(sc show "$unit" -p Result --value) == trigger-limit-hit ]]
    sc reset-failed "$unit"
done
[[ $(wc -l </tmp/hits) == 2 ]]
idle
