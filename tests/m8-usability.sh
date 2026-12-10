#!/usr/bin/env bash
# M8 black-box: usability parity items driven through real systemctl/busctl.
# - ConditionPathExists= (negated): unmet condition skips the start (inactive,
#   ConditionResult=no); ExecCondition= 1..255 skips, other failures fail.
# - %h/%U/%G resolve against User= (passwd), not the manager's own identity.
# - User= generates HOME/USER/LOGNAME/SHELL from passwd in system scope too.
# - StandardError=null silences the child's stderr.
# - Type=dbus + BusName=: readiness is the bus name appearing; After= on the
#   service guarantees name ownership (needs a message bus, hence the
#   dbus-broker setup mirroring m4-user).
set -euo pipefail

if [[ "${SL_IN_NS:-}" != 1 && "${SL_NO_NS:-}" != 1 ]]; then
    exec unshare --user --map-root-user --pid --fork --mount-proc \
        env SL_IN_NS=1 bash "$0" "$@"
fi
[[ "${SL_NO_NS:-}" = 1 ]] || mount -t tmpfs tmpfs /run
# dbus-broker-launch hardcodes /run/systemd/journal/socket as its log target
# and exits with ENOENT when absent; bind a drain in both modes (in a
# container the manager may not have bound its own drain yet).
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
units="$root/units"
mkdir -p "$units" "$root/home"
sc() { systemctl --no-pager --no-ask-password "$@"; }
wait_for() { local i; for i in $(seq 1 "$1"); do [[ -e "$2" ]] && return 0; sleep 0.1; done; echo "timed out: $2" >&2; return 1; }
wait_state() { local i; for i in $(seq 1 100); do sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0; sleep 0.1; done; echo "timed out: $1 -> $2" >&2; sc show "$1" -p ActiveState -p SubState -p Result >&2; return 1; }

# --- ConditionPathExists= ([Unit] section, systemd.unit(5)) ------------------
printf '%s\n' '[Unit]' 'ConditionPathExists=/nonexistent-sl-m8' \
    '[Service]' 'Type=oneshot' \
    "ExecStart=/bin/sh -c 'printf ran >$root/cond.ran'" \
    >"$units/cond-miss.service"
printf '%s\n' '[Unit]' "ConditionPathExists=$root/home" \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'printf ran >$root/cond-ok.ran'" \
    >"$units/cond-ok.service"
printf '%s\n' '[Unit]' "ConditionPathExists=!$root/home" \
    '[Service]' 'Type=oneshot' \
    "ExecStart=/bin/sh -c 'printf ran >$root/cond-neg.ran'" \
    >"$units/cond-neg.service"

# --- ExecCondition= (1..254 skips; 255 or abnormal exit fails) ---------------
printf '%s\n' '[Service]' 'Type=oneshot' \
    'ExecCondition=/bin/sh -c "exit 1"' \
    "ExecStart=/bin/sh -c 'printf ran >$root/execcond.ran'" \
    >"$units/execcond-skip.service"
# /bin/false exits 1, which is a skip, not a failure; use an exec failure
# (nonexistent binary -> EXIT_EXEC 203), which is abnormal per the man page.
printf '%s\n' '[Service]' 'Type=oneshot' \
    'ExecCondition=/nonexistent-sl-m8-cond' \
    "ExecStart=/bin/sh -c 'printf ran >$root/execcond-fail.ran'" \
    >"$units/execcond-fail.service"
# Exit 255 is a failure, not a skip (systemd.service(5): 1..254 skips).
printf '%s\n' '[Service]' 'Type=oneshot' \
    'ExecCondition=/bin/sh -c "exit 255"' \
    "ExecStart=/bin/sh -c 'printf ran >$root/execcond-255.ran'" \
    >"$units/execcond-255.service"
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    'ExecCondition=/bin/true' \
    "ExecStart=/bin/sh -c 'printf ran >$root/execcond-ok.ran'" \
    >"$units/execcond-ok.service"

# --- User= identity: specifiers and generated environment --------------------
# The passwd entry of the target user drives %h/%U/%G and HOME/USER/LOGNAME/
# SHELL, independent of the manager's inherited environment.
pw_name=$(getent passwd "$(id -u)" | cut -d: -f1)
pw_home=$(getent passwd "$(id -u)" | cut -d: -f6)
pw_shell=$(getent passwd "$(id -u)" | cut -d: -f7)
pw_uid=$(id -u)
pw_gid=$(id -g)
# RemainAfterExit=yes so wait_state can observe the settled state.
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "User=$pw_name" \
    'Environment="SPEC=h:%h U:%U G:%G"' \
    "ExecStart=/bin/sh -c 'printf \"HOME=[%%s] USER=[%%s] LOGNAME=[%%s] SHELL=[%%s] SPEC=[%%s]\\n\" \"\$HOME\" \"\$USER\" \"\$LOGNAME\" \"\$SHELL\" \"\$SPEC\" >$root/userenv.out'" \
    >"$units/userenv.service"

# --- StandardError=null ------------------------------------------------------
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' 'StandardError=null' \
    "ExecStart=/bin/sh -c 'echo visible; echo hidden >&2'" \
    >"$units/stderr-null.service"

# --- Inherited identity wins over passwd generation --------------------------
# The manager is started with USER/HOME/LOGNAME/SHELL set to sentinel values
# (see daemon launch below); services without User= must see those values,
# matching upstream's manager-environment precedence.
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'printf \"USER=[%%s] HOME=[%%s] LOGNAME=[%%s] SHELL=[%%s]\\n\" \"\$USER\" \"\$HOME\" \"\$LOGNAME\" \"\$SHELL\" >$root/inherit.out'" \
    >"$units/inherit.service"

# --- Exec* specifiers resolve after drop-ins ---------------------------------
# fragment has no User=; the drop-in supplies it. %h in ExecStart must expand
# to the drop-in user's home, not the manager's.
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'printf \"H=[%%s]\\n\" \"\$1\" >$root/dropin.out' sh %h" \
    >"$units/dropin-user.service"
mkdir -p "$units/dropin-user.service.d"
printf '%s\n' '[Service]' "User=$pw_name" \
    >"$units/dropin-user.service.d/user.conf"

# --- UnsetEnvironment= removes inherited manager variables ------------------
# The manager is started with SL_SECRET=leaked (see launch below); the unit
# must be able to strip it from the child's final environment.
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    'UnsetEnvironment=SL_SECRET' \
    "ExecStart=/bin/sh -c 'printf \"SECRET=[%%s] KEPT=[%%s]\\n\" \"\${SL_SECRET:-unset}\" \"\${SL_KEPT:-unset}\" >$root/unset.out'" \
    >"$units/unset-env.service"

# --- WorkingDirectory= with specifiers --------------------------------------
# %t expands to the runtime root (an absolute path not starting with '/'
# in the raw setting); the absolute-path check must run after expansion.
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    'WorkingDirectory=%t' \
    "ExecStart=/bin/sh -c 'pwd >$root/wd-spec.out'" \
    >"$units/wd-spec.service"

printf '%s\n' '[Unit]' 'Wants=cond-ok.service execcond-ok.service userenv.service stderr-null.service inherit.service dropin-user.service unset-env.service wd-spec.service' \
    >"$units/default.target"

# System-scope message bus for Type=dbus: dbus-broker on the standard
# system address, socket-activated by the manager's own client connection.
cat >"$root/broker.conf" <<EOF
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>system</type>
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
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=/run/dbus/system_bus_socket"
export BROKER_CONF="$root/broker.conf" BROKER_LOG="$root/broker.log"
mkdir -p /run/dbus
# dbus-broker's launcher reads /etc/machine-id itself (sd_id128_get_machine)
# and exits with ENOMEDIUM when it is empty. Container images ship an empty
# file and the broker here starts BEFORE the manager (which would initialize
# it in system mode). Seed it inside the container only; in namespace mode
# the host's valid machine-id is already present and must not be touched.
if [[ "${SL_NO_NS:-}" = 1 && ! -s /etc/machine-id ]]; then
    systemd-machine-id-setup >/dev/null 2>&1 ||
        python3 -c 'import uuid; print(uuid.uuid4().hex)' >/etc/machine-id
fi
python3 - <<'EOF' &
import os, socket
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
try:
    os.unlink("/run/dbus/system_bus_socket")
except FileNotFoundError:
    pass
s.bind("/run/dbus/system_bus_socket")
s.listen(128)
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
os.execv("/usr/bin/dbus-broker-launch", ["dbus-broker-launch", "--scope=system", "--config-file", os.environ["BROKER_CONF"]])
EOF
broker_pid=$!
for _ in $(seq 1 100); do [[ -S /run/dbus/system_bus_socket ]] && break; sleep 0.1; done
test -S /run/dbus/system_bus_socket

# --- Type=dbus + BusName= ----------------------------------------------------
# The service acquires its name only after a delay; the dependent unit must
# observe the name already owned when its ExecStart runs. python-dbus holds
# the connection open (busctl would release the name on exit).
cat >"$root/name-owner.py" <<'EOF'
import os, sys, time
import dbus
bus = dbus.bus.BusConnection(os.environ["DBUS_SYSTEM_BUS_ADDRESS"])
time.sleep(float(sys.argv[2]))
bus.request_name(sys.argv[1], dbus.bus.NAME_FLAG_DO_NOT_QUEUE)
time.sleep(300)
EOF
printf '%s\n' '[Service]' 'Type=dbus' 'BusName=org.example.SlOsd' 'TimeoutStartSec=10' \
    "ExecStart=/usr/bin/python3 $root/name-owner.py org.example.SlOsd 0.5" \
    >"$units/osd.service"
printf '%s\n' '[Unit]' 'After=osd.service' 'Requires=osd.service' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'busctl --no-pager list | grep -q org.example.SlOsd && printf ready >$root/osd-dep.ran'" \
    >"$units/osd-dep.service"
# BusName= never appears: the start must time out, not hang or succeed.
printf '%s\n' '[Service]' 'Type=dbus' 'BusName=org.example.SlNever' 'TimeoutStartSec=1' \
    'ExecStart=/bin/sleep 300' \
    >"$units/osd-never.service"

# Sentinel identity in the manager environment: inherited values must win
# over passwd generation for units without User= (upstream precedence).
USER=sentinel-user LOGNAME=sentinel-user HOME="$root/home" SHELL=/sentinel-shell \
    SL_SECRET=leaked SL_KEPT=kept \
    "$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
test -S /run/systemd/private

wait_state cond-ok.service active
wait_for 50 "$root/cond-ok.ran"
sc start cond-miss.service
wait_state cond-miss.service inactive
test ! -e "$root/cond.ran"
sc show cond-miss.service -p ConditionResult | grep -q 'ConditionResult=no'
sc start cond-neg.service
wait_state cond-neg.service inactive
test ! -e "$root/cond-neg.ran"
sc start cond-ok.service   # met condition: restart is a no-op on active oneshot
test -e "$root/cond-ok.ran"

sc start execcond-skip.service
wait_state execcond-skip.service inactive
test ! -e "$root/execcond.ran"
sc show execcond-skip.service -p ConditionResult | grep -q 'ConditionResult=no'
if sc start execcond-fail.service 2>/dev/null; then
    echo "ExecCondition failure must fail the unit" >&2; exit 1
fi
wait_state execcond-fail.service failed
test ! -e "$root/execcond-fail.ran"
if sc start execcond-255.service 2>/dev/null; then
    echo "ExecCondition exit 255 must fail the unit" >&2; exit 1
fi
wait_state execcond-255.service failed
test ! -e "$root/execcond-255.ran"
wait_state execcond-ok.service active
wait_for 50 "$root/execcond-ok.ran"

wait_state userenv.service active
wait_for 50 "$root/userenv.out"
grep -q "HOME=\\[$pw_home\\]" "$root/userenv.out"
grep -q "USER=\\[$pw_name\\]" "$root/userenv.out"
grep -q "LOGNAME=\\[$pw_name\\]" "$root/userenv.out"
grep -q "SHELL=\\[$pw_shell\\]" "$root/userenv.out"
grep -q "SPEC=\\[h:$pw_home U:$pw_uid G:$pw_gid\\]" "$root/userenv.out"
# The configured identity is exported on the Service interface too.
sc show userenv.service -p User -p Group | grep -q "^User=$pw_name$"
sc show userenv.service -p User -p Group | grep -q '^Group=$'
sc show dropin-user.service -p User | grep -q "^User=$pw_name$"
sc show stderr-null.service -p User | grep -q '^User=$'

wait_state stderr-null.service active
grep -q visible "$root/daemon.log"
if grep -q hidden "$root/daemon.log"; then
    echo "StandardError=null must silence stderr" >&2; exit 1
fi

wait_state inherit.service active
wait_for 50 "$root/inherit.out"
grep -q 'USER=\[sentinel-user\]' "$root/inherit.out"
grep -q 'LOGNAME=\[sentinel-user\]' "$root/inherit.out"
grep -q "HOME=\\[$root/home\\]" "$root/inherit.out"
grep -q 'SHELL=\[/sentinel-shell\]' "$root/inherit.out"

wait_state dropin-user.service active
wait_for 50 "$root/dropin.out"
grep -q "H=\\[$pw_home\\]" "$root/dropin.out"

wait_state unset-env.service active
wait_for 50 "$root/unset.out"
grep -q 'SECRET=\[unset\]' "$root/unset.out"
grep -q 'KEPT=\[kept\]' "$root/unset.out"

wait_state wd-spec.service active
wait_for 50 "$root/wd-spec.out"
test "$(cat "$root/wd-spec.out")" = /run

# Type=dbus: the dependent unit only runs once the name is owned.
sc start osd-dep.service
wait_state osd.service active
wait_state osd-dep.service active
wait_for 50 "$root/osd-dep.ran"
sc show osd.service -p Type | grep -q 'Type=dbus'
sc show osd.service -p BusName | grep -q 'BusName=org.example.SlOsd'
busctl --no-pager list | grep -q org.example.SlOsd
# Killing the main process with SIGTERM is a clean daemon exit upstream
# (is_clean_exit(), EXIT_CLEAN_DAEMON: SIGHUP/SIGINT/SIGTERM/SIGPIPE), so the
# service settles inactive/dead with Result=success, not failed; the name
# watch must be torn down with it. Verified against systemd 257 as PID 1.
kill "$(sc show osd.service -p MainPID --value)"
wait_state osd.service inactive
sc show osd.service -p Result | grep -q 'Result=success'
# Restart must work afterwards: the name watch was released with the unit.
sc start osd.service
wait_state osd.service active
busctl --no-pager list | grep -q org.example.SlOsd
sc stop osd.service
wait_state osd.service inactive
if sc start osd-never.service 2>/dev/null; then
    echo "Type=dbus with an unowned name must time out" >&2; exit 1
fi
wait_state osd-never.service failed
sc show osd-never.service -p Result | grep -q 'Result=timeout'

echo "m8-usability: OK"
