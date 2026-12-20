#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' Type=exec 'WorkingDirectory=/absent/dir' ExecStart=/bin/true >cwd.service
printf '%s\n' '[Service]' Type=exec 'StandardOutput=file:/absent/out' ExecStart=/bin/true >out.service
printf '%s\n' '[Service]' Type=exec ExecStart=/absent/bin >missing.service
printf '%s\n' '[Service]' Type=exec 'StandardInput=socket' ExecStart=/bin/true >input.service
printf '%s\n' '[Service]' Type=exec 'Group=sl-no-such-group' ExecStart=/bin/true >group.service
printf '%s\n' '[Service]' Type=simple 'User=sl-no-such-user' ExecStart=/bin/true >simple.service
boot
sc start simple
for _ in {1..50}; do
    sc is-failed --quiet simple && break
    sleep .05
done
[[ $(sc show simple -p ExecMainStatus --value) == 217 ]]
for pair in cwd:200 out:209 missing:203 input:208 group:216; do
    name=${pair%:*}
    if sc start "$name"; then exit 1; fi
    [[ $(sc show "$name" -p ExecMainStatus --value) == "${pair#*:}" ]]
    [[ $(sc show "$name" -p Result --value) == exit-code ]]
done
grep -F 'cwd.service: Failed at step CHDIR' "$root/log"
idle
