#!/usr/bin/env bash
# M5 acceptance: the static binary as real PID 1 in a rootless container,
# cold boot to multi-user.target, orphan reaping, SIGTERM shutdown.
# Usage: tests/pid1-container.sh <binary> [image]
set -euo pipefail
source "$(dirname "$0")/container-lib.sh"
binary=$(realpath "${1:?}")
image=$(sl_ctr_image "${2:-almalinux:10}")
inner=$(mktemp)
trap 'rm -f "$inner"' EXIT
cat >"$inner" <<'INNER'
#!/bin/bash
set -euo pipefail
mkdir -p /etc/systemd/system
printf '%s\n' '[Unit]' 'Description=pid1 boot demo' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
  'ExecStart=/bin/sh -c "printf booted >/tmp/booted"' >/etc/systemd/system/boot.service
printf '%s\n' '[Unit]' 'Wants=boot.service' >/etc/systemd/system/multi-user.target
ln -sf multi-user.target /etc/systemd/system/default.target
# PID 1: exec the manager; a sidecar checks readiness and asks for shutdown.
(
  for _ in $(seq 1 100); do [[ -S /run/systemd/private && -f /tmp/booted ]] && break; sleep 0.1; done
  test -f /tmp/booted
  systemctl --no-pager show boot.service -p ActiveState | grep -q ActiveState=active
  systemctl --no-pager show multi-user.target -p ActiveState | grep -q ActiveState=active
  systemctl --no-pager status boot.service | grep -q 'pid1 boot demo'
  # orphan reaping: grandchild reparented to PID 1 must not stay a zombie
  sh -c 'sleep 0.2 & exit 0'
  sleep 0.5
  z=$(awk '$4==1 && $3=="Z"' /proc/[0-9]*/stat 2>/dev/null | wc -l)
  test "$z" = 0
  echo PID1-CHECKS-OK
  kill -TERM 1
) &
exec /sl
INNER
chmod +x "$inner"
"${SL_CTR[@]}" --rm --pull=never -v "$binary:/sl:ro" -v "$inner:/init:ro" "$image" /init 2>&1 |
    grep -vE 'level=warning|outside systemd-lite|Unknown key|audit log'
