#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
# Exhaust the manager's hard descriptor budget with real service processes.
ulimit -Sn 48
ulimit -Hn 48
printf '%s\n' '[Service]' Type=exec 'ExecStart=/bin/sleep 90' >live.service
printf '%s\n' '[Service]' Type=exec 'ExecStart=/bin/sleep 90' >worker@.service
printf '%s\n' '[Unit]' Wants=worker@{1..64}.service >batch.target
boot
sc start live
pid=$(sc show live -p MainPID --value)
sc start batch.target
idle
[[ $(sc show live -p MainPID --value) == "$pid" ]]
# A failed start must leave neither a child nor a stale PID.
for _ in {1..50}; do
    sc show worker@{1..64}.service -p ActiveState -p MainPID >"$root/states"
    if ! grep -q '^ActiveState=failed' "$root/states"; then
        echo 'No pidfd pressure on this kernel'
    fi
    grep '^MainPID=[1-9]' "$root/states" | cut -d= -f2 | sort >"$root/pids" || :
    echo "$pid" >>"$root/pids"
    tr ' ' '\n' <"/proc/$mgr/task/$mgr/children" | sort >"$root/children"
    [[ $(sort "$root/pids") == "$(cat "$root/children")" ]] && break
    sleep .05
done
[[ $(sort "$root/pids") == "$(cat "$root/children")" ]]
[[ $(grep -c '^ActiveState=active' "$root/states") == $(grep -c '^MainPID=[1-9]' "$root/states") ]]
sc stop 'worker@*.service'
sc restart worker@1
sc stop worker@1 live
idle
[[ -z $(cat "/proc/$mgr/task/$mgr/children") ]]
