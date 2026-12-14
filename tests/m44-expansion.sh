#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
cat >identity@.service <<'UNIT'
[Unit]
Documentation=https://example.org/%i
[Service]
Type=oneshot
User=%i
Group=%I
PassEnvironment=KEEP_%i
UnsetEnvironment=DROP_%i
Environment=DROP_%i=yes
ExecSearchPath=/tmp/bin-%i
ExecStart=/bin/test %u:%U:%g:%G = root:0:root:0
ExecStart=/bin/test %P:%J:%f:%%i = identity:identity:/0:%%i
ExecStart=/bin/sh -c 'test -z "$DROP_0"'
UNIT
printf '%s\n' '[Socket]' ListenStream=/run/owned-%i SocketUser=%i SocketGroup=%I >identity@.socket
printf '%s\n' '[Timer]' 'OnActiveSec=%is' 'OnCalendar=*-*-* %i:00:00' >identity@.timer
printf '%s\n' '[Service]' 'User=%z' 'ExecStart=/bin/touch /tmp/unsafe' >bad.service
mkdir -p /tmp/bin-0
ln -s /bin/true /tmp/bin-0/only-here
printf "%s\n" "[Service]" Type=oneshot "ExecSearchPath=/tmp/bin-%i" ExecStart=only-here >search@.service
boot
sc start identity@0.service
sc start search@0.service
prop() { sc show "$1" -p "$2" --value; }
[[ $(prop identity@0.service User) == 0 && $(prop identity@0.service Group) == 0 ]]
[[ $(prop identity@0.service PassEnvironment) == KEEP_0 ]]
[[ $(prop identity@0.service UnsetEnvironment) == DROP_0 ]]
[[ $(prop identity@0.service Documentation) == https://example.org/0 ]]
sc start identity@0.socket
[[ $(prop identity@0.socket SocketUser) == 0 && $(prop identity@0.socket SocketGroup) == 0 ]]
[[ $(prop identity@5.timer TimersMonotonic) == *5s* ]]
[[ -n $(prop identity@5.timer TimersCalendar) ]]
if sc start bad.service; then exit 1; fi
[[ $(prop bad.service LoadState) == bad-setting && ! -e /tmp/unsafe ]]
printf '%s\n' '[Service]' 'User=%i' ExecStart=/bin/true '[Install]' 'DefaultInstance=%U' WantedBy=test.target >login@.service
printf '%s\n' '[Unit]' Description=Test >test.target
printf '%s\n' '[Service]' Type=oneshot 'StandardOutput=file:%t/output-%i' 'ExecStart=/bin/echo %i' >output@.service
sc daemon-reload
sc enable login@.service
test -L test.target.wants/login@0.service
sc start output@0.service
[[ $(cat /run/output-0) == 0 ]]
