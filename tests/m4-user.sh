#!/usr/bin/env bash
# M4 black-box: systemctl --user / busctl --user against the same binary in
# user scope. Paths must live under $XDG_RUNTIME_DIR; the user bus is supplied
# by dbus-broker (not implemented here). Runs in a disposable container.
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

# dbus-broker's launcher reads /etc/machine-id itself and exits with
# ENOMEDIUM when empty; the user-mode manager does not initialize it (only
# system mode does). Container images ship an empty file: seed it inside
# the container only, never touch a host machine-id.
if [[ ! -s /etc/machine-id ]]; then
    systemd-machine-id-setup >/dev/null 2>&1 ||
        python3 -c 'import uuid; print(uuid.uuid4().hex)' >/etc/machine-id
fi
# dbus-broker-launch logs to the journal socket and exits with ECONNREFUSED
# when nothing is bound there; the user-mode manager does not bind a drain
# (only system mode does). Bind one, retrying past a stale
# inode left by an earlier test in the same container.
mkdir -p /run/systemd/journal
rm -f /run/systemd/journal/socket
python3 - <<'EOF' &
import os, socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
for _ in range(100):
    try:
        s.bind("/run/systemd/journal/socket")
        break
    except OSError:
        try:
            os.unlink("/run/systemd/journal/socket")
        except OSError:
            pass
        time.sleep(0.1)
while True:
    s.recv(65536)
EOF
journal_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/journal/socket ]] && break; sleep 0.1; done
test -S /run/systemd/journal/socket
binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    for p in "${daemon_pid:-}" "${journal_pid:-}"; do
        [[ -n "$p" ]] || continue
        kill "$p" 2>/dev/null || true
        for _ in $(seq 1 20); do kill -0 "$p" 2>/dev/null || break; sleep 0.05; done
        kill -KILL "$p" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT

export XDG_RUNTIME_DIR="$root/run"
export DBUS_SESSION_BUS_ADDRESS="unix:path=$XDG_RUNTIME_DIR/bus"
export XDG_CONFIG_HOME="$root/config"
export HOME="$root/home"
mkdir -p "$XDG_RUNTIME_DIR"
chmod 0700 "$XDG_RUNTIME_DIR"
units="$XDG_CONFIG_HOME/systemd/user"
mkdir -p "$units"

printf '%s\n' \
    '[Unit]' 'Description=M4 user demo' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'printf started >$root/started'" \
    "ExecStop=/bin/sh -c 'printf stopped >$root/stopped'" \
    >"$units/demo.service"
# systemd.exec(5) "Environment Variables Set or Propagated by the Service
# Manager": the user manager propagates $XDG_RUNTIME_DIR and the session bus
# address, and generates $USER/$LOGNAME/$HOME/$SHELL from passwd only when
# its own environment does not already carry them (manager environment
# precedence, see the inherited-identity unit below).
printf '%s\n' '[Service]' 'Type=oneshot' \
    "ExecStart=/bin/sh -c 'printf \"USER=[%%s] LOGNAME=[%%s] HOME=[%%s] SHELL=[%%s] XRD=[%%s] DBA=[%%s]\\n\" \"\$USER\" \"\$LOGNAME\" \"\$HOME\" \"\$SHELL\" \"\$XDG_RUNTIME_DIR\" \"\$DBUS_SESSION_BUS_ADDRESS\" >$root/uenv.out'" \
    >"$units/uenv.service"
# Inherited identity wins over passwd generation (upstream source order).
printf '%s\n' '[Service]' 'Type=oneshot' \
    "ExecStart=/bin/sh -c 'printf \"USER=[%%s] HOME=[%%s]\\n\" \"\$USER\" \"\$HOME\" >$root/uenv-inherit.out'" \
    >"$units/uenv-inherit.service"
# Unit Environment= wins over the manager-generated identity variables.
printf '%s\n' '[Service]' 'Type=oneshot' \
    'Environment=HOME=/unit-wins' \
    "ExecStart=/bin/sh -c 'printf \"HOME=[%%s] USER=[%%s]\\n\" \"\$HOME\" \"\$USER\" >$root/uenv2.out'" \
    >"$units/uenv-override.service"
# WorkingDirectory=~ resolves to the passwd home, independent of HOME.
pw_home=$(getent passwd "$(id -u)" | cut -d: -f6)
printf '%s\n' '[Service]' 'Type=oneshot' 'WorkingDirectory=~' \
    "ExecStart=/bin/sh -c 'pwd >$root/tilde.out'" \
    >"$units/tilde.service"
# Materialize the distro socket activation topology in the test unit path.
printf '%s\n' '[Unit]' 'Wants=demo.service dbus.socket' 'Requires=basic.target' 'After=basic.target' \
    >"$units/default.target"
printf '%s\n' '[Unit]' 'Description=Basic System' 'Requires=sysinit.target' 'After=sysinit.target' \
    >"$units/basic.target"
printf '%s\n' '[Unit]' 'Description=System Initialization' \
    >"$units/sysinit.target"
printf '%s\n' '[Unit]' 'Description=D-Bus User Message Bus Socket' \
    '[Socket]' 'ListenStream=%t/bus' \
    >"$units/dbus.socket"
# Mirror the distro dbus.service (alias of dbus-broker.service): the
# manager binds %t/bus itself and socket-activates the launcher, exactly
# like the distro chain. A fallback launcher binding the same path would
# race the manager's own bind (EADDRINUSE) and leave nobody serving.
printf '%s\n' '[Unit]' 'Description=D-Bus User Message Bus' \
    'Requires=dbus.socket' 'After=dbus.socket' \
    '[Service]' 'Type=notify' 'Sockets=dbus.socket' \
    "ExecStart=/usr/bin/dbus-broker-launch --scope user --config-file $root/broker.conf" \
    >"$units/dbus.service"
# Include a system-only unit to verify scope isolation.
system_units=/run/systemd/system
mkdir -p "$system_units"
printf '%s\n' '[Service]' 'Type=oneshot' 'ExecStart=/bin/true' \
    >"$system_units/system-only.service"

# User bus: dbus-broker on $XDG_RUNTIME_DIR/bus.
cat >"$root/broker.conf" <<EOF
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>user</type>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*"/>
    <allow send_type="method_call"/>
    <allow send_type="signal"/>
    <allow receive_sender="*"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF
# The launcher connects to the scope's systemd private socket on startup.
# Sentinel identity in the manager environment: inherited values must be
# propagated as-is (upstream manager-environment precedence).
USER=sentinel-user LOGNAME=sentinel-user HOME="$root/sentinel-home" SHELL=/sentinel-shell \
    "$binary" --user --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do
    [[ -S "$XDG_RUNTIME_DIR/systemd/private" && -S "$XDG_RUNTIME_DIR/systemd/notify" ]] && break
    sleep 0.1
done
test -S "$XDG_RUNTIME_DIR/systemd/private"
test -S "$XDG_RUNTIME_DIR/systemd/notify"
test ! -e /run/systemd/private
for _ in $(seq 1 100); do [[ -S "$XDG_RUNTIME_DIR/bus" ]] && break; sleep 0.1; done
test -S "$XDG_RUNTIME_DIR/bus"
export DBUS_SESSION_BUS_ADDRESS="unix:path=$XDG_RUNTIME_DIR/bus"

sc() { systemctl --user --no-pager --no-ask-password "$@"; }
wait_state() {
    local i
    for i in $(seq 1 100); do
        sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0
        sleep 0.1
    done
    echo "timed out waiting for $1 to become $2" >&2
    return 1
}

wait_state demo.service active
sc status demo.service | grep -q 'M4 user demo'
# Identity variables: the inherited sentinel values win over passwd.
sc start uenv.service
for _ in $(seq 1 50); do [[ -e "$root/uenv.out" ]] && break; sleep 0.1; done
grep -q 'USER=\[sentinel-user\]' "$root/uenv.out"
grep -q 'LOGNAME=\[sentinel-user\]' "$root/uenv.out"
grep -q "HOME=\\[$root/sentinel-home\\]" "$root/uenv.out"
grep -q 'SHELL=\[/sentinel-shell\]' "$root/uenv.out"
grep -q "XRD=\\[$XDG_RUNTIME_DIR\\]" "$root/uenv.out"
# The user manager propagates the session bus address (systemd.exec(5)).
grep -q "DBA=\\[unix:path=$XDG_RUNTIME_DIR/bus\\]" "$root/uenv.out"
sc start uenv-inherit.service
for _ in $(seq 1 50); do [[ -e "$root/uenv-inherit.out" ]] && break; sleep 0.1; done
grep -q 'USER=\[sentinel-user\]' "$root/uenv-inherit.out"
grep -q "HOME=\\[$root/sentinel-home\\]" "$root/uenv-inherit.out"
sc start uenv-override.service
for _ in $(seq 1 50); do [[ -e "$root/uenv2.out" ]] && break; sleep 0.1; done
grep -q 'HOME=\[/unit-wins\]' "$root/uenv2.out"
grep -q 'USER=\[sentinel-user\]' "$root/uenv2.out"
sc start tilde.service
for _ in $(seq 1 50); do [[ -e "$root/tilde.out" ]] && break; sleep 0.1; done
test "$(cat "$root/tilde.out")" = "$pw_home"
sc show demo.service -p ActiveState -p SubState -p MainPID | grep -q 'ActiveState=active'
sc show demo.service -p FragmentPath | grep -q "$units/demo.service"
sc show system-only.service -p LoadState | grep -q 'LoadState=not-found'

sc stop demo.service
test -f "$root/stopped"
wait_state demo.service inactive
rm -f "$root/started"
sc start demo.service
test -f "$root/started"
sc restart demo.service
wait_state demo.service active

sc list-units --all | grep 'demo.service' >/dev/null
sc list-unit-files | grep 'demo.service' >/dev/null
sc daemon-reload
if sc status nonexistent.service >/dev/null 2>&1; then
    echo "status of nonexistent user unit should fail" >&2
    exit 1
fi
sc show nonexistent.service -p LoadState | grep -q 'LoadState=not-found'

# The manager owns org.freedesktop.systemd1 on the user bus; busctl --user
# reaches it through dbus-broker, not the private socket.
for _ in $(seq 1 100); do
    busctl --user --no-pager list 2>/dev/null | grep -q 'org.freedesktop.systemd1' && break
    sleep 0.1
done
busctl --user --no-pager list | grep 'org.freedesktop.systemd1' >/dev/null
busctl --user call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager GetUnit s demo.service | grep -q '/org/freedesktop/systemd1/unit/demo_2eservice'
busctl --user call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/demo_2eservice \
    org.freedesktop.DBus.Properties GetAll s "" | grep '"ExecStart"' >/dev/null

echo "m4-user OK"
