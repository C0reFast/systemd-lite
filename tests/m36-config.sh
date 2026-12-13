#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
mkdir /tmp/flag
cat >sample.service <<'UNIT'
[Unit]
ConditionDirectoryNotEmpty=/tmp/flag
AssertDirectoryNotEmpty=/tmp/flag
[Service]
RuntimeDirectory=keep
RuntimeDirectoryPreserve=yes
Type=oneshot
ExecStart=/bin/sh -c "echo %b %H %v >/tmp/expanded"
UNIT
printf '%s\n' '[Service]' ExecStart=/bin/true '[Install]' WantedBy=multi-user.target >worker@.service
mkdir "$root/units-preset"
echo 'enable worker@.service red blue' >"$root/units-preset/10-workers.preset"
boot
sc start sample
[[ ! -e /tmp/expanded ]]
touch /tmp/flag/file
sc start sample
[[ $(cat /tmp/expanded) == "$(tr -d - </proc/sys/kernel/random/boot_id) $(uname -n) $(uname -r)" ]]
[[ -d /run/keep && $(sc show sample -p RuntimeDirectoryPreserve --value) == yes ]]
sc set-property sample.service RemainAfterExit=yes RestartSec=2s
sc daemon-reload
sc start sample
sc is-active --quiet sample
sc stop sample
sc revert sample.service
sc daemon-reload
[[ $(sc show sample -p RemainAfterExit --value) == no ]]
sc preset worker@.service
for instance in red blue; do [[ -L multi-user.target.wants/worker@$instance.service ]]; done
idle
