#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source tests/container-lib.sh
for distro in almalinux rockylinux; do
    fixture=$(bash tests/prepare-container-image.sh "$distro:9")
    image=localhost/sl-services:$distro-9
    "$SL_CTR_NAME" build -t "$image" --build-arg BASE_IMAGE="$fixture" -f tests/real-services/rpm.Dockerfile tests/real-services
    bash tests/container-test.sh "${1:-build/src/systemd-lite}" m35-rpm "$image"
done
