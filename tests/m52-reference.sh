#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
chmod 755 "$root" "$root/units"
printf '%s\n' '[Unit]' DefaultDependencies=no Wants=sample.service >default.target
cat > sample.service <<'UNIT'
[Unit]
DefaultDependencies=no
[Service]
Type=exec
StandardOutput=null
StandardError=null
Nice=6
UMask=0077
LimitNOFILE=128:256
LimitCORE=0
LimitNPROC=512
SupplementaryGroups=daemon
Restart=on-failure
RestartSteps=2
RestartMaxDelaySec=4s
WatchdogSec=40s
RuntimeMaxSec=90s
ExecStart=/bin/sleep 90
UNIT
runuser -u nobody -- env SYSTEMD_UNIT_PATH="$PWD" SYSTEMD_GENERATOR_PATH="" /usr/lib/systemd/systemd --system --test --unit=default.target >"$root/dump"
boot
idle
sc is-active --quiet sample
sc show sample >"$root/show"
python3 - "$root/dump" "$root/show" <<'PY'
import sys
reference = {}
active = False
for line in open(sys.argv[1]):
    if line.startswith('\t') and not line.startswith('\t\t') and ' Unit ' in line:
        active = line.endswith(' Unit sample.service:\n')
    if active and ': ' in line.strip():
        key, value = line.strip().split(': ', 1)
        reference[key] = value
actual = dict(line.rstrip('\n').split('=', 1) for line in open(sys.argv[2]) if '=' in line)
keys = ['UMask', 'Nice', 'SupplementaryGroups', 'LimitCORE', 'LimitCORESoft',
        'LimitNPROC', 'LimitNPROCSoft', 'LimitNOFILE', 'LimitNOFILESoft',
        'Restart', 'RestartSteps', 'NotifyAccess', 'RestartSec', 'RestartMaxDelaySec',
        'WatchdogSec', 'RuntimeMaxSec']
for key in keys:
    prop = key.removesuffix('Sec') + 'USec' if key.endswith('Sec') else key
    assert reference[key] == actual[prop], (key, reference[key], actual[prop])
print(f'{len(keys)} properties match the distro systemd test transaction')
PY
sc stop sample
