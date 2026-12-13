#!/usr/bin/env bash
# Build with package access, then run the application checks offline.
set -euo pipefail
cd "$(dirname "$0")/../.."
source tests/container-lib.sh
binary=$(realpath "${1:-build/src/systemd-lite}")
image=localhost/sl-services:debian-13
bash tests/prepare-container-image.sh debian:13 >/dev/null
"$SL_CTR_NAME" build -t "$image" tests/real-services
bash tests/container-test.sh "$binary" m20-real-services "$image"
