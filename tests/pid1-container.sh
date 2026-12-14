#!/usr/bin/env bash
# M5 acceptance: the static binary as real PID 1 in a rootless container,
# cold boot to multi-user.target, orphan reaping, SIGTERM shutdown.
# Usage: tests/pid1-container.sh <binary> [image]
set -euo pipefail
source "$(dirname "$0")/container-lib.sh"
binary=$(realpath "${1:?}")
image=$(sl_ctr_image "${2:-almalinux:10}")
inner=$(mktemp)
name="sl-pid1-test-$$"
trap '"$SL_CTR_NAME" rm -f "$name" >/dev/null 2>&1 || true; rm -f "$inner"' EXIT
cat >"$inner" <<'INNER'
#!/bin/bash
set -euo pipefail
mkdir -p /etc/systemd/system
printf '%s\n' '[Unit]' 'Description=pid1 boot demo' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
  'ExecStart=/bin/test "${SL_BOOT_ENV}" = from-container' \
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
  # Leave a start request waiting behind an activating notify service.
  printf '%s\n' '[Service]' 'Type=notify' 'ExecStart=/bin/sleep 300' >/etc/systemd/system/blocker.service
  printf '%s\n' '[Unit]' 'Requires=blocker.service' 'After=blocker.service' \
      '[Service]' 'ExecStart=/usr/bin/touch /tmp/unwanted' >/etc/systemd/system/waiting.service
  systemctl --no-block start waiting.service
  for _ in $(seq 50); do
      [[ "$(systemctl show blocker.service -p ActiveState --value)" == activating ]] && break
      sleep .1
  done
  test "$(systemctl show blocker.service -p ActiveState --value)" = activating
  test "$(systemctl show waiting.service -p ActiveState --value)" = inactive
  echo PID1-CHECKS-OK
  kill -TERM 1
) &
exec /sl --unit-path=/etc/systemd/system
INNER
chmod +x "$inner"
"${SL_CTR[@]}" -d --name "$name" --pull=never --network=none -e SL_BOOT_ENV=from-container -v "$binary:/sl:ro" -v "$inner:/init:ro" "$image" /init >/dev/null
rc=$(timeout 30 "$SL_CTR_NAME" wait "$name") || { "$SL_CTR_NAME" logs "$name" >&2; exit 1; }
test "$rc" = 0
"$SL_CTR_NAME" logs "$name" 2>&1 | grep 'PID1-CHECKS-OK'
if "$SL_CTR_NAME" cp "$name:/tmp/unwanted" - >/dev/null 2>&1; then
    echo "PID 1 dispatched a waiting start during shutdown" >&2
    exit 1
fi
