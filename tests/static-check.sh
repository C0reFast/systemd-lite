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

# Keep resolved ELF relocations so references (including function pointers)
# remain inspectable after the static linker has resolved their symbols.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
has_loader_reference() {
    awk '$1 ~ /^[0-9a-f]+$/ && $5 ~ /^(dlopen|dlmopen|dlsym|dlvsym|dlclose)(@.*)?$/ {found=1} END {exit !found}' "$1"
}
# Exercise a resolved call on the native build architectures. The pointer
# relocation also covers an indirect call target on other architectures.
case $(uname -m) in
    aarch64) call='bl dlopen' ;;
    x86_64|i?86) call='call dlopen' ;;
    *) call='.dc.a dlopen' ;;
esac
cat >"$tmp/control.s" <<ASM
.global _start, dlopen
.text
_start:
$call
.section .text.loader,"ax"
dlopen:
.byte 0
ASM
as -o "$tmp/control.o" "$tmp/control.s"
ld --emit-relocs -static -o "$tmp/control" "$tmp/control.o"
readelf -rW "$tmp/control" >"$tmp/relocs"
has_loader_reference "$tmp/relocs"
readelf -rW "$binary" >"$tmp/relocs"
grep -Eq "Relocation section '[.]rela?[.]text'" "$tmp/relocs"
if has_loader_reference "$tmp/relocs"; then
    echo "Static binary references a runtime loader entry point" >&2
    exit 1
fi
