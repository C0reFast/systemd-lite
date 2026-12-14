#!/usr/bin/env bash
# Real PID 1 and distro journald, with a private unit topology and persistent /run.
set -euo pipefail
tests_dir=$(realpath "$(dirname "$0")")
source "$tests_dir/container-lib.sh"
binary=$(realpath "${1:?}")
image=$(sl_ctr_image "${2:-localhost/systemd-lite-test:debian-13}")
name="sl-journal-$$"
trap '"$SL_CTR_NAME" rm -f "$name" >/dev/null 2>&1 || true' EXIT

"${SL_CTR[@]}" -d --name "$name" --pull=never --network=none -e SL_TEST_CONTAINER=1 \
    -v "$binary:/sl:ro" -v "$tests_dir:/tests:ro" "$image" bash /tests/journal-init.bash >/dev/null
for n in 1 2; do
    if (( n == 2 )); then
        "$SL_CTR_NAME" restart -t 5 "$name" >/dev/null
    fi
    "$SL_CTR_NAME" exec "$name" bash /tests/journal-init.bash "$n" || {
        "$SL_CTR_NAME" logs "$name" >&2
        exit 1
    }
done
echo JOURNAL-RESTART-OK
