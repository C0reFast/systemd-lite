#!/usr/bin/env bash
# Build the test fixture from the same runtime stage used by the examples.
set -euo pipefail
cd "$(dirname "$0")/.."
source tests/container-lib.sh

image=${1:?}
case "$image" in
    almalinux:9|almalinux:10|rockylinux:9|rockylinux:10) dockerfile=examples/rpm.Dockerfile ;;
    debian:13) dockerfile=examples/debian13.Dockerfile ;;
    *) echo "Unsupported test base image: $image" >&2; exit 1 ;;
esac

tag=${image/:/-}
runtime="localhost/systemd-lite-runtime:$tag"
fixture="localhost/systemd-lite-test:$tag"
"$SL_CTR_NAME" build --target runtime --build-arg "BASE_IMAGE=$(sl_ctr_image "$image")" \
    -f "$dockerfile" -t "$runtime" examples >&2
"$SL_CTR_NAME" build --build-arg "BASE_IMAGE=$runtime" \
    -f tests/container-image.Dockerfile -t "$fixture" tests >&2
printf '%s\n' "$fixture"
