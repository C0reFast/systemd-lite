#!/usr/bin/env bash
# With SL_PREVIOUS_BINARY, container-test.sh also mounts the previous release read-only.
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' Type=oneshot 'ExecStart=/bin/touch /tmp/tick' >legacy.service
printf '%s\n' '[Timer]' OnUnitActiveSec=1min >legacy.timer
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 60' >live.service
printf '%s\n' '[Service]' Type=oneshot RemainAfterExit=yes ExecStart=/bin/true >future.service
printf '%s\n' '[Service]' Type=oneshot RemainAfterExit=yes \
    "ExecStart=/bin/sh -c 'echo hit >>/tmp/kept'" >kept.service
printf '%s\n' '[Service]' Type=oneshot "ExecStart=/bin/sh -c 'echo hit >>/tmp/once'" >once.service
printf '%s\n' '[Timer]' OnBootSec=200ms AccuracySec=1ms >once.timer
current=$binary
if [[ -x /previous ]]; then
    binary=/previous
    "$binary" --version
fi
boot
sc start live future legacy.timer kept
sc start legacy once.timer
for _ in {1..80}; do [[ -s /tmp/once ]] && break; sleep .05; done
[[ -s /tmp/once ]]
idle
pid=$(sc show live -p MainPID --value)
kill -KILL "$mgr"
wait "$mgr" || :
# The normal matrix also exercises a versionless snapshot missing the old timestamps.
sed -i '/^format=/d; /^inactive_exit/d; /^active_exit/d; /^changed/d' /run/systemd-lite/legacy.service
echo 'unknown_field=ok' >>/run/systemd-lite/live.service
sed -i '/^format=/d' /run/systemd-lite/future.service
echo 'format=999' >>/run/systemd-lite/future.service
binary=$current
boot
[[ $(sc show live -p MainPID --value) == "$pid" ]]
[[ $(sc show future -p ActiveState --value) == inactive ]]
[[ $(sc show legacy.timer -p NextElapseUSecMonotonic --value) != infinity ]]
# Preserve an original snapshot without synthetic edits.
[[ $(sc show kept -p SubState --value) == exited ]]
sc start kept
[[ $(wc -l </tmp/kept) == 1 ]]
grep -Fx format=1 /run/systemd-lite/live.service
sleep .5
[[ $(wc -l </tmp/once) == 1 ]]
sc stop live legacy.timer kept once.timer
idle
