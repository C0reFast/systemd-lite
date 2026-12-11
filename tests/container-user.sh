#!/usr/bin/env bash
# Real distro USER-image boot, phase 1: the manager starts as a non-root user
# (docker USER) with no --user flag, no XDG_RUNTIME_DIR and a root-owned /run.
# Plain `systemd-lite` must behave like --user, derive the home runtime
# fallback, and unprivileged CLI verbs must read the live daemon state.
# Phase 2 reruns with a writable /run tmpfs and a populated machine-id: the
# documented /run/user/<uid> runtime plus the distro user dbus-broker,
# exercised by real systemctl --user / busctl --user clients.
# Usage: tests/container-user.sh <binary> [image]
set -euo pipefail
source "$(dirname "$0")/container-lib.sh"
binary=$(realpath "${1:?}")
image=$(sl_ctr_image "${2:-almalinux:9}")
inner=$(mktemp)
checks=$(mktemp)
checks2=$(mktemp)
mid=$(mktemp)
printf '%s\n' 0123456789abcdef0123456789abcdef >"$mid"
cat >"$checks" <<'CHECKS'
set -euo pipefail
export HOME=/tmp
wait_for() {
    local i
    for i in $(seq 1 300); do
        eval "$1" && return 0
        sleep 0.1
    done
    echo "timed out: $1" >&2
    return 1
}
wait_for '[[ -S "$HOME/.local/state/systemd-lite/runtime/systemd/private" ]]' ||
    { cat /tmp/sl.log >&2; exit 1; }
wait_for 'test "$(/sl show default.target -p ActiveState 2>/dev/null)" = ActiveState=active'
# The user unit search path is in effect: the distro user dbus.socket exists.
/sl show dbus.socket -p LoadState | grep -q 'LoadState=loaded'
# A system-scope unit must NOT be visible.
/sl show systemd-journald.service -p LoadState | grep -q 'LoadState=not-found'
mkdir -p "$HOME/.config/systemd/user"
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 60' 'Restart=on-failure' 'RestartSec=100ms' >"$HOME/.config/systemd/user/owned.service"
/sl daemon-reload
/sl start owned.service
private="unix:path=$HOME/.local/state/systemd-lite/runtime/systemd/private"
prop() {
    busctl --address="$private" get-property org.freedesktop.systemd1 \
        /org/freedesktop/systemd1/unit/owned_2eservice org.freedesktop.systemd1.Service "$1"
}
read -r _ pid <<<"$(prop MainPID)"
test "$pid" -gt 1
test "$(awk '{print $4}' "/proc/$pid/stat")" = 1
kill -KILL "$pid"
wait_for '[[ "$(prop NRestarts)" = "u 1" ]]'
/sl stop owned.service
echo CONTAINER-USER-FALLBACK-OK
kill -TERM 1
CHECKS
cat >"$checks2" <<'CHECKS2'
set -euo pipefail
export HOME=/tmp
wait_for() {
    local i
    for i in $(seq 1 300); do
        eval "$1" && return 0
        sleep 0.1
    done
    echo "timed out: $1" >&2
    return 1
}
# Writable /run (docker --tmpfs /run) and a populated machine-id: the
# documented /run/user/<uid> runtime, the distro user dbus-broker, and real
# systemctl --user / busctl --user clients with XDG_RUNTIME_DIR exported.
export XDG_RUNTIME_DIR="/run/user/$(id -u)"
wait_for '[[ -S "$XDG_RUNTIME_DIR/systemd/private" ]]' ||
    { cat /tmp/sl.log >&2; exit 1; }
wait_for 'systemctl --user --no-pager show dbus.service -p ActiveState 2>/dev/null | grep -q ActiveState=active' ||
    { cat /tmp/sl.log >&2; exit 1; }
wait_for 'busctl --user --no-pager list 2>/dev/null | grep -q org.freedesktop.systemd1'
systemctl --user --no-pager show default.target -p ActiveState | grep -q ActiveState=active
echo CONTAINER-USER-BUS-OK
kill -TERM 1
CHECKS2
cat >"$inner" <<'INNER'
#!/bin/bash
(
    set -euo pipefail
    source "${CHECKS_FILE:-/checks}"
) >/tmp/checks.log 2>&1 &
exec /sl >/tmp/sl.log 2>&1
INNER
chmod +x "$inner"
chmod 0755 "$inner" "$checks" "$checks2" "$mid"
name="sl-user-test-$$"
trap '"$SL_CTR_NAME" rm -f "$name" >/dev/null 2>&1 || true; rm -f "$inner" "$checks" "$checks2" "$mid"' EXIT
run_phase() { # run_phase <checks-file> <marker> [extra runtime args...]
    local cf=$1 marker=$2
    shift 2
    "${SL_CTR[@]}" -d --name "$name" --pull=never --user 1000:1000 \
        -e HOME=/tmp -e CHECKS_FILE=/checks-phase \
        -v "$binary:/sl:ro" -v "$inner:/init:ro" -v "$cf:/checks-phase:ro" \
        "$@" "$image" /init >/dev/null
    for _ in $(seq 1 300); do
        # The checks end with `kill -TERM 1`; the container exiting 0 is the
        # success signal (exec into a dying PID 1 is unreliable).
        local state rc
        state=$("$SL_CTR_NAME" inspect "$name" --format '{{.State.Status}}' 2>/dev/null || echo gone)
        if [[ "$state" != running ]]; then
            rc=$("$SL_CTR_NAME" inspect "$name" --format '{{.State.ExitCode}}' 2>/dev/null || echo 1)
            "$SL_CTR_NAME" rm -f "$name" >/dev/null 2>&1 || true
            if [[ "$rc" == 0 ]]; then
                echo "$marker"
                return 0
            fi
            echo "container-user checks failed (exit $rc)" >&2
            return 1
        fi
        sleep 0.2
    done
    echo "container-user checks timed out" >&2
    return 1
}
run_phase "$checks" CONTAINER-USER-FALLBACK-OK
run_phase "$checks2" CONTAINER-USER-BUS-OK \
    --tmpfs /run:rw,mode=1777 \
    --tmpfs /run/user:rw,mode=1777 \
    --tmpfs /run/systemd:rw,mode=1777 \
    -v "$mid:/etc/machine-id:ro"
