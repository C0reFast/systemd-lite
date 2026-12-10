#!/usr/bin/env bash
# Full acceptance run inside containers, nothing touches the host runtime.
# Usage: tests/container-all.sh [binary]
#   binary defaults to build/src/systemd-lite (build it first: ninja -C build).
# Runtime: docker when available, else rootless podman (container-lib.sh).
# Every black-box script runs with SL_NO_NS=1: the container already provides
# the isolation, and Docker's default seccomp profile forbids unshare(CLONE_NEWUSER).
set -euo pipefail
cd "$(dirname "$0")/.."
source tests/container-lib.sh

binary=$(realpath "${1:-build/src/systemd-lite}")
[[ -x "$binary" ]] || { echo "build first: ninja -C build" >&2; exit 1; }

blackbox=(m1-cli m1-specifiers m1-daemon m1-service m2-dbus m3-activation
          m4-user m5-timer-path m6-install m7-socket-boot m8-usability
          m9-transient m10-kill m11-restart m12-jobs-credentials)

fails=0
for image in "$(sl_ctr_image almalinux:9)" "$(sl_ctr_image almalinux:10)"; do
    echo "=== black-box suite: $image ==="
    "${SL_CTR[@]}" --rm --pull=never -e SL_NO_NS=1 \
        -v "$binary:/sl:ro" -v "$PWD/tests:/tests:ro" "$image" bash -c '
        fails=0
        for t in '"${blackbox[*]}"'; do
            printf "%-16s " "$t"
            if bash /tests/$t.sh /sl >/tmp/$t.log 2>&1; then
                echo OK
            else
                echo FAIL; tail -3 /tmp/$t.log; fails=1
            fi
        done
        bash /tests/static-check.sh /sl && echo "static-linking   OK" || fails=1
        exit $fails' || fails=1
done

echo "=== pid1 cold boot ==="
tests/pid1-container.sh "$binary" || fails=1
echo "=== distro system bus boot ==="
tests/container-bus.sh "$binary" || fails=1
echo "=== unprivileged user image ==="
tests/container-user.sh "$binary" || fails=1
echo "=== client version matrix ==="
tests/matrix-container.sh "$binary" || fails=1

if (( fails )); then
    echo "container-all: FAILURES" >&2
    exit 1
fi
echo "container-all: ALL OK"
