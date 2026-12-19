#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
echo 'sl-extra:x:47321:' >>/etc/group
cat >/tmp/check.py <<'PY'
import os, resource, sys
assert os.getpriority(os.PRIO_PROCESS, 0) == 6
assert os.umask(0) == 0o077
assert resource.getrlimit(resource.RLIMIT_NOFILE) == (128, 256)
assert resource.getrlimit(resource.RLIMIT_CORE) == (0, 0)
assert resource.getrlimit(resource.RLIMIT_NPROC) == (512, 512)
assert set(os.getgroups()) == {47321, 47322}
open('/tmp/' + sys.argv[1], 'w').close()
PY
cat >check.service <<'UNIT'
[Service]
Type=oneshot
User=nobody
UMask=0077
Nice=6
LimitNOFILE=128:256
LimitCORE=0
LimitNPROC=512
SupplementaryGroups=bad
SupplementaryGroups=
SupplementaryGroups=sl-extra 47322
ExecStartPre=/usr/bin/python3 /tmp/check.py pre
ExecStart=/usr/bin/python3 /tmp/check.py main
UNIT
boot
sc start check
[[ -f /tmp/pre && -f /tmp/main ]]
[[ $(sc show check -p LimitNOFILESoft --value) == 128 ]]
[[ $(sc show check -p LimitNOFILE --value) == 256 ]]
[[ $(sc show check -p Nice --value) == 6 ]]
[[ $(sc show check -p SupplementaryGroups --value) == 'sl-extra 47322' ]]
bc StartTransientUnit 'ssa(sv)a(sa(sv))' dynamic.service replace 9 \
    ExecStart 'a(sasb)' 1 /usr/bin/python3 3 python3 /tmp/check.py dynamic false \
    UMask u 63 Nice i 6 SupplementaryGroups as 2 sl-extra 47322 LimitNOFILE t 256 LimitNOFILESoft t 128 \
    LimitCORE t 0 LimitNPROC t 512 Type s oneshot 0
idle
[[ -f /tmp/dynamic ]]
sed -i '/^Limit/d; /^Nice/d; /^UMask/d; /^Supplementary/d' check.service
sc daemon-reload
[[ $(sc show check -p LimitNOFILE --value) != 256 ]]
[[ -z $(sc show check -p SupplementaryGroups --value) ]]
if bc StartTransientUnit 'ssa(sv)a(sa(sv))' invalid.service replace 3 \
    ExecStart 'a(sasb)' 1 /bin/true 1 true false LimitNOFILESoft t 128 LimitNOFILE t 64 0; then
    exit 1
fi
