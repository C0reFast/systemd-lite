#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

binary=$(realpath "${1:?}")
[[ $("$binary" --version) == "systemd-lite "* ]]
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
export SYSTEMD_LITE_RUNTIME="$root/run"
units="$root/units"
mkdir -p "$units/demo.service.d"
printf '%s\n' \
    '[Unit]' 'Description=M1 demo' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'printf started >$root/started'" \
    "ExecStop=/bin/sh -c 'printf stopped >$root/stopped'" \
    >"$units/demo.service"
printf '%s\n' '[Service]' 'Environment=M1_DROPIN=yes' >"$units/demo.service.d/override.conf"

"$binary" --test-mode --unit-path="$units" start demo.service
test "$(cat "$root/started")" = started
"$binary" --test-mode --unit-path="$units" show demo.service -p ActiveState -p SubState -p Environment
"$binary" --test-mode --unit-path="$units" stop demo.service
test "$(cat "$root/stopped")" = stopped
