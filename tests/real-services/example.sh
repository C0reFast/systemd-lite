#!/usr/bin/env bash
# Exercise the standalone example without bind mounts or host networking.
set -euo pipefail
cd "$(dirname "$0")/../.."
source tests/container-lib.sh
image=${1:-localhost/systemd-lite:services}
id=$("${SL_CTR[@]}" -d --pull=never --network=none "$image")
cleanup() {
    if (($?)); then "$SL_CTR_NAME" logs --tail 60 "$id" >&2; fi
    "$SL_CTR_NAME" rm -f "$id" >/dev/null
}
trap cleanup EXIT
for boot in 1 2; do
    if ((boot == 2)); then "$SL_CTR_NAME" start "$id" >/dev/null; fi
    for _ in {1..60}; do
        [[ $("$SL_CTR_NAME" inspect -f '{{.State.Status}}' "$id") == running ]]
        if "$SL_CTR_NAME" exec "$id" /usr/local/bin/check-services 2>/dev/null; then break; fi
        sleep 1
    done
    "$SL_CTR_NAME" exec "$id" bash -ec '
        [[ $(cat /proc/1/comm) == systemd-lite ]]
        /usr/local/bin/check-services
        busctl --system status org.freedesktop.systemd1
        systemctl reload nginx
        systemctl restart redis-server
        /usr/local/bin/check-services
    '
    "$SL_CTR_NAME" stop -t 30 "$id" >/dev/null
    [[ $("$SL_CTR_NAME" inspect -f '{{.State.ExitCode}}' "$id") == 0 ]]
    echo "Services boot and shutdown $boot OK"
done
