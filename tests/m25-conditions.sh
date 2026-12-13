#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
mkdir service.d
printf '%s\n' '[Service]' Environment=SHARED=present >service.d/common.conf
printf '%s\n' '[Unit]' ConditionPathIsDirectory=/etc/passwd '[Service]' ExecStart=/bin/false >skip.service
printf '%s\n' '[Unit]' AssertPathExists=/tmp/absent '[Service]' ExecStart=/bin/true >reject.service
printf '%s\n' '[Unit]' ConditionFileNotEmpty=/etc/passwd 'AssertPathIsDirectory=/tmp' '[Service]' Type=oneshot \
    Environment=INSTANCE=%I 'ExecStart=/bin/sh -c "env >/tmp/output"' >item@.service
boot
sc start skip
[[ $(sc show skip -p ConditionResult --value) == no ]]
if sc start reject; then exit 1; fi
[[ $(sc show reject -p AssertResult --value) == no ]]
sc start 'item@hi\x20there.service'
grep -Fx 'INSTANCE=hi there' /tmp/output
grep -Fx SHARED=present /tmp/output
idle
