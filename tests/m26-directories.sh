#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
cat >dirs.service <<'UNIT'
[Service]
Type=oneshot
RemainAfterExit=yes
RuntimeDirectory=sl-test/a sl-test/b
StateDirectory=sl-test/state
CacheDirectory=sl-test/cache
LogsDirectory=sl-test/log
StateDirectoryMode=0700
ExecStart=/bin/sh -c "env >/tmp/dirs"
UNIT
boot
sc start dirs
grep -Fx RUNTIME_DIRECTORY=/run/sl-test/a:/run/sl-test/b /tmp/dirs
grep -Fx STATE_DIRECTORY=/var/lib/sl-test/state /tmp/dirs
grep -Fx CACHE_DIRECTORY=/var/cache/sl-test/cache /tmp/dirs
grep -Fx LOGS_DIRECTORY=/var/log/sl-test/log /tmp/dirs
[[ $(stat -c %a /var/lib/sl-test/state) == 700 && -d /run/sl-test/b ]]
sc stop dirs
[[ ! -e /run/sl-test && -d /var/lib/sl-test/state && -d /var/cache/sl-test/cache && -d /var/log/sl-test/log ]]
ln -s /tmp /run/sl-test
if sc start dirs; then exit 1; fi
[[ ! -e /tmp/a ]]
idle
