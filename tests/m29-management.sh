#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 90' '[Install]' WantedBy=multi-user.target >"$root/linked.service"
cp "$root/linked.service" sample.service
mkdir -p "$root/units-preset"
printf 'disable sample.service\nenable *\n' >"$root/units-preset/10-test.preset"
boot
sc link "$root/linked.service"
[[ $(readlink linked.service) == "$root/linked.service" ]]
sc start linked
sc stop linked
sc enable sample
[[ -L multi-user.target.wants/sample.service ]]
sc preset sample
[[ ! -e multi-user.target.wants/sample.service ]]
sc set-property sample.service RestartSec=3s
sed -i "/^ExecStart=/aTimeoutStopSec=7s" sample.service
[[ $(sc show sample -p RestartUSec --value) == 3s ]]
sc daemon-reload
[[ $(sc show sample -p TimeoutStopUSec --value) == 7s ]]
[[ $(sc show sample -p RestartUSec --value) == 3s ]]
sc revert sample.service
sc daemon-reload
[[ $(sc show sample -p TimeoutStopUSec --value) == 7s ]]
[[ $(sc show sample -p RestartUSec --value) != 3s && -f sample.service ]]
idle
