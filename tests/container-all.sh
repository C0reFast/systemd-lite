#!/usr/bin/env bash
# Full acceptance run inside containers, nothing touches the host runtime.
# Usage: tests/container-all.sh [binary [base image ...]]
#   binary defaults to build/src/systemd-lite (build it first: ninja -C build).
# Runtime: docker when available, else rootless podman (container-lib.sh).
set -euo pipefail
cd "$(dirname "$0")/.."
source tests/container-lib.sh

binary=$(realpath "${1:-build/src/systemd-lite}")
[[ -x "$binary" ]] || { echo "build first: ninja -C build" >&2; exit 1; }
if (( $# > 0 )); then
    shift
fi
images=("${SL_TEST_BASE_IMAGES[@]}")
if (( $# > 0 )); then
    images=("$@")
fi

blackbox=(m1-cli m1-specifiers m1-daemon m1-service m2-dbus m3-activation
          m4-user m5-timer-path m6-install m7-socket-boot m8-usability
          m9-transient m10-kill m11-restart m12-jobs-credentials m13-lifecycle m14-review m15-boundaries
          m16-stress m17-concurrency m18-semantics m19-features m21-transactions m22-adoption m23-notify m24-restore m25-conditions m26-directories m27-hooks m28-transient m29-management m30-limits
          m32-reliability m36-config m39-trigger m43-journal m44-expansion m45-symlinks m46-slices m47-recovery m48-notify m49-execution m50-supervision m51-index m53-upgrade m54-fds m61-diagnostics m59-snapshot m56-extend m57-watchdog m58-exited m55-pressure
          m63-assert m64-offline m65-deadline m66-reloading m67-consumed m68-boot m69-resources m71-lifecycle)

report_failure() {
    local image=$1 name=$2 detail=${3:-}
    if [[ ${GITHUB_ACTIONS:-} == true ]]; then
        if (( ${#detail} > 1500 )); then detail=${detail: -1500}; fi
        detail=${detail//%/%25}
        detail=${detail//$'\r'/%0D}
        detail=${detail//$'\n'/%0A}
        printf '::error::%s %s failed %s\n' "$image" "$name" "$detail"
    fi
}

run_suite() {
    local image=$1 fixture=$2 test_name output fails=0
    echo "=== black-box suite: $image ==="
    for test_name in "${blackbox[@]}" static-check; do
        printf "%-20s " "$test_name"
        if output=$(bash tests/container-test.sh "$binary" "$test_name" "$fixture" 2>&1); then
            echo OK
        else
            printf 'FAIL\n%s\n' "$output"
            report_failure "$image" "$test_name" "$output"
            fails=1
        fi
    done

    echo "=== pid1 cold boot: $image ==="
    tests/pid1-container.sh "$binary" "$fixture" || {
        report_failure "$image" pid1-container
        fails=1
    }
    if [[ $image == debian:13 ]]; then
        bash tests/container-journal.sh "$binary" "$fixture" || {
            report_failure "$image" container-journal
            fails=1
        }
        bash tests/container-test.sh "$binary" m52-reference "$fixture" || {
            report_failure "$image" m52-reference
            fails=1
        }
    fi
    echo "=== distro system bus boot: $image ==="
    tests/container-bus.sh "$binary" "$fixture" || {
        report_failure "$image" container-bus
        fails=1
    }
    echo "=== unprivileged user image: $image ==="
    tests/container-user.sh "$binary" "$fixture" || {
        report_failure "$image" container-user
        fails=1
    }
    return "$fails"
}

fails=0
fixtures=()
workers=()
if [[ ${SL_TEST_PARALLEL:-0} == 1 ]]; then
    logs=$(mktemp -d)
    trap 'rm -rf "$logs"' EXIT
fi
for image in "${images[@]}"; do
    echo "=== prepare test image: $image ==="
    if ! fixture=$(bash tests/prepare-container-image.sh "$image"); then
        report_failure "$image" prepare-container-image
        fails=1
        continue
    fi
    fixtures+=("$fixture")
    if [[ ${SL_TEST_PARALLEL:-0} == 1 ]]; then
        run_suite "$image" "$fixture" >"$logs/${#fixtures[@]}" 2>&1 &
        workers+=("$!")
    else
        run_suite "$image" "$fixture" || fails=1
    fi
done

for i in "${!workers[@]}"; do
    wait "${workers[i]}" || fails=1
    cat "$logs/$((i+1))"
done

if (( ${#fixtures[@]} > 0 )); then
    echo "=== client version matrix ==="
    tests/matrix-container.sh "$binary" "${fixtures[@]}" || {
        report_failure matrix matrix-container
        fails=1
    }
fi

if (( fails )); then
    echo "container-all: FAILURES" >&2
    exit 1
fi
echo "container-all: ALL OK"
