#!/usr/bin/env bash
# Real distro cold boot: empty /etc/machine-id, dbus-broker socket activation,
# system bus ownership, enable/disable, and an explicit unprivileged user manager.
# Usage: tests/container-bus.sh <binary> [image]
set -euo pipefail
source "$(dirname "$0")/container-lib.sh"
binary=$(realpath "${1:?}")
image=$(sl_ctr_image "${2:-almalinux:9}")
inner=$(mktemp)
checks=$(mktemp)
output=$(mktemp)
trap 'rm -f "$inner" "$checks" "$output"' EXIT
cat >"$inner" <<'CHECKS'
sc() { systemctl --no-pager --no-ask-password "$@"; }
wait_for() {
    local i
    for i in $(seq 1 300); do
        eval "$1" && return 0
        sleep 0.1
    done
    echo "timed out: $1" >&2
    return 1
}
# AlmaLinux 10's minimal image ships no privilege-drop tool (no runuser, su,
# or setpriv); a tiny ctypes setuid/setgid exec helper covers both images.
as_user() {
    python3 - "$@" <<'PYEOF'
import os, pwd, sys
pw = pwd.getpwnam("sluser")
os.setgroups([])
os.setgid(pw.pw_gid)
os.setuid(pw.pw_uid)
os.execvp(sys.argv[1], sys.argv[1:])
PYEOF
}

wait_for '[[ -S /run/systemd/private ]]' || { cat /tmp/sl.log >&2; exit 1; }
test "$(wc -c </etc/machine-id)" -eq 33
wait_for 'busctl --no-pager list 2>/dev/null | grep -q org.freedesktop.DBus'
wait_for 'busctl --no-pager list 2>/dev/null | grep -q org.freedesktop.systemd1'
wait_for "sc show dbus.service -p ActiveState | grep -q 'ActiveState=active'" ||
    { cat /tmp/sl.log >&2; exit 1; }
sc show dbus.socket -p ActiveState | grep -q 'ActiveState=active'

printf '%s\n' \
    '[Unit]' 'Description=container install demo' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' 'ExecStart=/bin/true' \
    '[Install]' 'WantedBy=multi-user.target' \
    >/etc/systemd/system/container-install-demo.service
# M60: private control must survive broker loss and the public name must return.
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 180' >/etc/systemd/system/survivor.service
sc start survivor
survivor=$(sc show survivor -p MainPID --value)
check_ref() {
    timeout 8 python3 - <<'PYTHON'
import dbus
bus = dbus.SystemBus()
manager = dbus.Interface(bus.get_object('org.freedesktop.systemd1', '/org/freedesktop/systemd1'),
                         'org.freedesktop.systemd1.Manager')
manager.RefUnit('survivor.service')
manager.UnrefUnit('survivor.service')
PYTHON
}
check_ref
for attempt in 1 2; do
    broker=$(sc show dbus.service -p MainPID --value)
    [[ $broker -gt 1 ]]
    kill -KILL "$broker"
    wait_for '[[ $(sc show dbus.service -p MainPID --value) != "$broker" ]]'
    [[ $(sc show survivor -p MainPID --value) == "$survivor" ]]
    sc start dbus.service
    wait_for 'timeout 3 busctl --system get-property org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager Version'
    check_ref
done
sc stop survivor

sc enable container-install-demo.service
test -L /etc/systemd/system/multi-user.target.wants/container-install-demo.service
test "$(sc is-enabled container-install-demo.service || true)" = enabled
sc disable container-install-demo.service
test ! -e /etc/systemd/system/multi-user.target.wants/container-install-demo.service

useradd -m sluser
as_user busctl --system get-property org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager Version
if as_user busctl --system call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ClearJobs; then
    echo "Unprivileged system bus write succeeded" >&2
    exit 1
fi
uid=$(id -u sluser)
install -d -m 0700 -o sluser -g sluser "/run/user/$uid"
as_user env HOME=/home/sluser XDG_RUNTIME_DIR="/run/user/$uid" \
    /sl --user >/tmp/sl-user.log 2>&1 &
wait_for "[[ -S /run/user/$uid/systemd/private ]]"
wait_for "[[ -S /run/user/$uid/bus ]]"
wait_for "as_user env HOME=/home/sluser XDG_RUNTIME_DIR=/run/user/$uid \
    busctl --user --no-pager list 2>/dev/null | grep -q org.freedesktop.systemd1" ||
    { cat /tmp/sl-user.log >&2; exit 1; }
as_user env HOME=/home/sluser XDG_RUNTIME_DIR="/run/user/$uid" \
    busctl --address="unix:path=/run/user/$uid/systemd/private" \
    get-property org.freedesktop.systemd1 \
    /org/freedesktop/systemd1/unit/dbus_2esocket \
    org.freedesktop.systemd1.Socket Listen |
    grep -F "\"/run/user/$uid/bus\""
as_user env HOME=/home/sluser XDG_RUNTIME_DIR="/run/user/$uid" \
    systemctl --user --no-pager show default.target -p ActiveState |
    grep -q 'ActiveState=active'
as_user env HOME=/home/sluser XDG_RUNTIME_DIR="/run/user/$uid" \
    busctl --user --no-pager list | grep -q 'org.freedesktop.systemd1'

mkdir -p "/home/sluser/.config/systemd/user"
printf '%s\n' \
    '[Unit]' 'Description=user install demo' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' 'ExecStart=/bin/true' \
    '[Install]' 'WantedBy=default.target' \
    >/home/sluser/.config/systemd/user/user-install-demo.service
chown -R sluser:sluser /home/sluser/.config
as_user env HOME=/home/sluser XDG_RUNTIME_DIR="/run/user/$uid" \
    systemctl --user enable user-install-demo.service
test -L /home/sluser/.config/systemd/user/default.target.wants/user-install-demo.service
as_user env HOME=/home/sluser XDG_RUNTIME_DIR="/run/user/$uid" \
    systemctl --user disable user-install-demo.service
test ! -e /home/sluser/.config/systemd/user/default.target.wants/user-install-demo.service

as_user env XDG_RUNTIME_DIR="/run/user/$uid" busctl --user call org.freedesktop.systemd1 \
    /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ClearJobs
echo CONTAINER-BUS-USER-OK
CHECKS
cp "$inner" "$checks"
cat >"$inner" <<'INNER'
#!/bin/bash
set -euo pipefail
# Some package installers seed this file while building the test image.
# Exercise first-boot initialization on every distribution.
: >/etc/machine-id
(
    set -euo pipefail
    trap 'kill -TERM 1' EXIT
    source /checks
) &
exec /sl >/tmp/sl.log 2>&1
INNER
chmod +x "$inner"
"${SL_CTR[@]}" --rm --pull=never -v "$binary:/sl:ro" -v "$inner:/init:ro" -v "$checks:/checks:ro" "$image" /init | tee "$output"
grep -qx CONTAINER-BUS-USER-OK "$output"
