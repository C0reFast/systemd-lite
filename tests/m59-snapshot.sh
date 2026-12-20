#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' Type=exec 'ExecStart=/bin/sleep 60' >live.service
boot
file=/run/systemd-lite/live.service
mkdir "$file"
sc start live
pid=$(sc show live -p MainPID --value)
grep -F 'live.service: Failed to save state' "$root/log"
[[ $(grep -Fc 'live.service: Failed to save state' "$root/log") == 1 ]]
[[ $(sc show -p SystemState --value) == degraded ]]
rmdir "$file"
for _ in {1..100}; do
    [[ -f $file ]] && grep -qx "main_pid=$pid" "$file" && break
    sleep .05
done
grep -qx 'active=active' "$file"
[[ $(sc show -p SystemState --value) == running ]]
kill -KILL "$mgr"
wait "$mgr" || :
boot
[[ $(sc show live -p MainPID --value) == "$pid" ]]
sc stop live
idle
