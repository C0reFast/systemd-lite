#!/usr/bin/env bash
# Usage: bash tests/container-test.sh <binary> <test name> [image]
set -euo pipefail
tests_dir=$(realpath "$(dirname "$0")")
binary=$(realpath "${1:?}")
test_name=${2:?}
[[ $test_name =~ ^(static-check|m[0-9]+-[a-z-]+)$ && -f "$tests_dir/$test_name.sh" ]] || {
    echo "Unknown test: $test_name" >&2
    exit 1
}
[[ -x "$binary" ]] || { echo "Build the executable first: $binary" >&2; exit 1; }

source "$tests_dir/container-lib.sh"
image=$(sl_ctr_image "${3:-${SL_TEST_IMAGE:-almalinux:10}}")
previous=()
if [[ $test_name == m53-upgrade && -n ${SL_PREVIOUS_BINARY:-} ]]; then
    old=$(realpath "$SL_PREVIOUS_BINARY")
    [[ -f $old && -x $old ]] || exit 1
    previous=(-v "$old:/previous:ro")
fi
exec "${SL_CTR[@]}" --rm --pull=never --network=none -e SL_TEST_CONTAINER=1 \
    "${previous[@]}" -e SL_BATCH_WORKERS -e SL_SOAK_ROUNDS -e SL_SOAK_SECONDS \
    -v "$binary:/sl:ro" -v "$tests_dir:/tests:ro" "$image" bash "/tests/$test_name.sh" /sl
