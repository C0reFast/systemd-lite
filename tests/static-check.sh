#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

binary=${1:?}
output=$(ldd "$binary" 2>&1 || true)
if [[ "$output" != *"not a dynamic executable"* && "$output" != *"statically linked"* ]]; then
    printf '%s\n' "$output" >&2
    exit 1
fi
if readelf -d "$binary" | grep '(NEEDED)' >/dev/null; then
    readelf -d "$binary" >&2
    exit 1
fi
if nm -u "$binary" | grep -E '\b(dlopen|dlsym|dlclose)\b' >/dev/null; then
    nm -u "$binary" >&2
    exit 1
fi
