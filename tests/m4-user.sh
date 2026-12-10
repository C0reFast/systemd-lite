#!/usr/bin/env bash
# M4 black-box: systemctl --user / busctl --user against the same binary in
# user scope. Paths must live under $XDG_RUNTIME_DIR; the user bus is supplied
# by dbus-broker (not implemented here). Runs in an unprivileged user+PID ns.
set -euo pipefail

if [[ "${SL_IN_NS:-}" != 1 && "${SL_NO_NS:-}" != 1 ]]; then
    exec unshare --user --map-root-user --pid --fork --mount-proc \
        env SL_IN_NS=1 bash "$0" "$@"
fi

[[ "${SL_NO_NS:-}" = 1 ]] || mount -t tmpfs tmpfs /run
# dbus-broker's launcher reads /etc/machine-id itself and exits with
# ENOMEDIUM when empty; the user-mode manager does not initialize it (only
# system mode does). Container images ship an empty file: seed it inside
# the container only, never touch a host machine-id.
if [[ "${SL_NO_NS:-}" = 1 && ! -s /etc/machine-id ]]; then
    systemd-machine-id-setup >/dev/null 2>&1 ||
        python3 -c 'import uuid; print(uuid.uuid4().hex)' >/etc/machine-id
fi
[[ "${SL_NO_NS:-}" = 1 ]] || mkdir -p /run/systemd/journal
# dbus-broker-launch logs to the journal socket and exits with ECONNREFUSED
# when nothing is bound there; the user-mode manager does not bind a drain
# (only system mode does). Bind one in both modes, retrying past a stale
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
    for p in "${daemon_pid:-}" "${broker_pid:-}" "${journal_pid:-}"; do
        [[ -n "$p" ]] || continue
        kill "$p" 2>/dev/null || true
        for _ in $(seq 1 20); do kill -0 "$p" 2>/dev/null || break; sleep 0.05; done
        kill -KILL "$p" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT

# Inside the fresh namespace /run is a new tmpfs: never inherit the host's
# XDG_RUNTIME_DIR (bind would hit the live host bus with EADDRINUSE).
if [[ "${SL_NO_NS:-}" = 1 ]]; then
    export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/sl-user-run-$$}"
else
    export XDG_RUNTIME_DIR=/run/user/0
fi
[[ "${SL_NO_NS:-}" != 1 ]] || mkdir -p "$XDG_RUNTIME_DIR"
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
# WorkingDirectory=~ resolves to the passwd home of the running user, not
# to the sentinel $HOME in the manager environment. A private mount
# namespace lets us bind a writable directory over the real home, which is
# often inaccessible inside the user namespace.
pw_home=$(getent passwd "$(id -u)" | cut -d: -f6)
tilde_ok=1
if [[ "${SL_IN_NS:-}" = 1 && "${SL_TILDE_NS:-}" != 1 ]]; then
    mkdir -p "$root/pwhome"
    if unshare --mount bash -c 'mount --bind "$1" "$2" && cd "$2"' _ "$root/pwhome" "$pw_home" 2>/dev/null; then
        exec unshare --mount env SL_TILDE_NS=1 bash -c '
            mount --bind "$1" "$2" || exit 1
            exec bash "$0" "$3"' "$0" "$root/pwhome" "$pw_home" "$binary"
    fi
    # Cannot shadow the home (no mount privileges): fall back to asserting
    # the non-fatal "-" form below instead of the exact directory.
    tilde_ok=0
fi
printf '%s\n' '[Service]' 'Type=oneshot' \
    "WorkingDirectory=$([[ $tilde_ok = 1 ]] || printf -- -)~" \
    "ExecStart=/bin/sh -c 'pwd >$root/tilde.out'" \
    >"$units/tilde.service"
# Mirror the distro default.target (systemd.special(7)): basic.target pulls
# in sockets.target, whose wants include the distro dbus.socket, so the
# distro user bus binds $XDG_RUNTIME_DIR/bus. Without this chain the distro
# bus never starts and the fallback launcher below is not reliable across
# distros (observed failing on Ubuntu 22.04). When the distro socket wins
# the bind race the launcher exits quietly.
# In container mode --unit-path= replaces the search path, so the distro
# chain is invisible: materialize the same topology in the test units dir.
if [[ "${SL_NO_NS:-}" = 1 ]]; then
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
else
    printf '%s\n' '[Unit]' 'Wants=demo.service' 'Requires=basic.target' 'After=basic.target' \
        >"$units/default.target"
fi
# A system-scope unit with the same name must NOT be visible in user scope.
system_units="${SL_NO_NS:+$root/system-units}"
system_units="${system_units:-/run/systemd/system}"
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
# Container mode must not scan the distro's user units (host-side state);
# the test topology above is self-contained.
USER=sentinel-user LOGNAME=sentinel-user HOME="$root/sentinel-home" SHELL=/sentinel-shell \
    "$binary" --user --test-mode ${SL_NO_NS:+--unit-path="$units"} >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do
    [[ -S "$XDG_RUNTIME_DIR/systemd/private" && -S "$XDG_RUNTIME_DIR/systemd/notify" ]] && break
    sleep 0.1
done
test -S "$XDG_RUNTIME_DIR/systemd/private"
test -S "$XDG_RUNTIME_DIR/systemd/notify"
[[ "${SL_NO_NS:-}" = 1 ]] || test ! -e /run/systemd/private
# dbus-broker-launch requires the listener via socket activation (LISTEN_FDS).
export BROKER_CONF="$root/broker.conf" BROKER_LOG="$root/broker.log"
# Namespace mode only: the distro dbus.socket may win the bind race before
# the fallback launcher runs. In container mode dbus.service above is
# activated by the manager, so no fallback is needed (or possible).
if [[ "${SL_NO_NS:-}" != 1 ]]; then
    python3 - "$XDG_RUNTIME_DIR/bus" <<'EOF' &
import os, socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(sys.argv[1])
s.listen(128)
# SD_LISTEN_FDS_START is 3 and must be inheritable; bash may hold the script
# on fd 3. detach() keeps the descriptor open (close() would hit the same fd).
fd = s.detach()
if fd != 3:
    os.dup2(fd, 3, inheritable=True)
    os.close(fd)
os.set_inheritable(3, True)
os.environ["LISTEN_FDS"] = "1"
os.environ["LISTEN_PID"] = str(os.getpid())
logfd = os.open(os.environ["BROKER_LOG"], os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
os.dup2(logfd, 1); os.dup2(logfd, 2)
if logfd > 2:
    os.close(logfd)
os.execv("/usr/bin/dbus-broker-launch", ["dbus-broker-launch", "--scope=user", "--config-file", os.environ["BROKER_CONF"]])
EOF
    broker_pid=$!
fi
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
if [[ $tilde_ok = 1 ]]; then
    test "$(cat "$root/tilde.out")" = "$pw_home"
else
    # Fallback path: at minimum "~" must not resolve to the sentinel $HOME
    # and the "-" prefix must keep an inaccessible home non-fatal.
    test -e "$root/tilde.out"
    test "$(cat "$root/tilde.out")" != "$root/sentinel-home"
fi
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
