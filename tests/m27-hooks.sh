#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
printf '%s\n' '[Unit]' StopWhenUnneeded=yes '[Service]' 'ExecStart=/bin/sleep 90' >backend.service
for app in a b; do
    printf '%s\n' '[Unit]' Requires=backend.service After=backend.service '[Service]' 'ExecStart=/bin/sleep 90' >"$app.service"
done
printf '%s\n' '[Unit]' OnSuccess=ok.service OnFailure=bad.service OnFailureJobMode=ignore-requirements '[Service]' Type=oneshot ExecStart=/bin/true >done.service
printf '%s\n' '[Service]' Type=oneshot 'ExecStart=/bin/touch /tmp/ok' >ok.service
printf '%s\n' '[Unit]' Requires=absent.service '[Service]' Type=oneshot 'ExecStart=/bin/touch /tmp/bad' >bad.service
boot
sc start a b
sc stop a
sc is-active --quiet backend
sc stop b
idle
[[ $(sc show backend -p ActiveState --value) == inactive ]]
sc start done
idle
[[ -f /tmp/ok && ! -f /tmp/bad ]]
rm /tmp/ok
sed -i s/true/false/ done.service
sc daemon-reload
if sc start done; then exit 1; fi
idle
[[ ! -f /tmp/ok && -f /tmp/bad ]]
[[ $(sc show done -p OnFailureJobMode --value) == ignore-requirements ]]
