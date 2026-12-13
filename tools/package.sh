#!/usr/bin/env bash
# Run on each native Linux builder after a Meson release build.
set -euo pipefail
cd "$(dirname "$0")/.."
build=${1:-build}
version=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$build/meson-info/intro-projectinfo.json")
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ && ${RELEASE_TAG:-v$version} == "v$version" ]]
case $(uname -m) in
    x86_64) arch=amd64 ;;
    aarch64) arch=arm64 ;;
    *) exit 1 ;;
esac
name=systemd-lite-v$version-linux-$arch
image=systemd-lite:v$version-debian13-$arch
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p dist "$tmp/$name" "$tmp/build/src"
install -m755 "$build/src/systemd-lite" "$tmp/$name/systemd-lite"
cp LICENSE vendor/REVISION "$tmp/$name/"
cp vendor/libcap/License "$tmp/$name/LICENSE.libcap"
cp "$tmp/$name/systemd-lite" "$tmp/build/src/"
docker build --target system -f examples/debian13.Dockerfile -t "$image" "$tmp"
bash tests/release-image.sh "$image" "$version"
tar -czf "dist/$name.tar.gz" -C "$tmp" "$name"
docker save "$image" | gzip -1 >"dist/$name-debian13.docker.tar.gz"
