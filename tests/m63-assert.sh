#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Unit]' AssertPathExists=/tmp/gate '[Service]' 'ExecStart=/bin/sleep 60' >gate.service
printf '%s\n' '[Unit]' Requires=gate.service After=gate.service '[Service]' 'ExecStart=/bin/sleep 60' >client.service
boot
if sc start client; then exit 1; fi
[[ $(sc show gate -p AssertResult --value) == no ]]
[[ $(sc show client -p MainPID --value) == 0 ]]
touch /tmp/gate
sc start client
sc is-active --quiet client
sc stop client gate
idle
