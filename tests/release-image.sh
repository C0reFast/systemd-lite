#!/usr/bin/env bash
# Validate the packaged binary and PID 1 without host mounts.
set -euo pipefail
cd "$(dirname "$0")/.."
source tests/container-lib.sh
image=${1:?}
version=${2:?}
[[ $("${SL_CTR[@]}" --rm --pull=never --network=none "$image" --version) == "systemd-lite $version" ]]
id=$("${SL_CTR[@]}" -d --pull=never --network=none --entrypoint /bin/sh "$image" -ec '
    mkdir /tmp/units
    cd /tmp/units
    printf "%s\n" "[Unit]" Wants=probe.service >multi-user.target
    printf "%s\n" "[Service]" "ExecStart=/bin/sleep 90" >probe.service
    exec /usr/bin/systemd-lite --unit-path=/tmp/units
')
trap '"$SL_CTR_NAME" rm -f "$id" >/dev/null' EXIT
"$SL_CTR_NAME" exec "$id" bash -ec '
    for _ in {1..100}; do
        [[ -S /run/systemd/private ]] && systemctl is-active --quiet probe && break
        sleep .05
    done
    systemctl is-active probe
    busctl --address=unix:path=/run/systemd/private call org.freedesktop.systemd1 \
        /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ListJobs
'
"$SL_CTR_NAME" stop -t 15 "$id" >/dev/null
[[ $("$SL_CTR_NAME" inspect -f '{{.State.ExitCode}}' "$id") == 0 ]]
