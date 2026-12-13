#!/usr/bin/env bash
# M9 black-box: transient units through the real Manager API
# (StartTransientUnit, man/org.freedesktop.systemd1.xml) with real
# systemd-run / busctl / systemctl clients, plus the broker activation
# paths that depend on it: a D-Bus service file without SystemdService=
# (the broker builds dbus-<unique>-<escaped>@<n>.service itself) and
# SetEnvironment forwarding of UpdateActivationEnvironment. Runs in a disposable container.
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

mkdir -p /run/systemd/system
binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    for p in "${daemon_pid:-}" "${broker_pid:-}" "${journal_pid:-}"; do
        [[ -n "$p" ]] || continue
        kill "$p" 2>/dev/null || true
    done
    pkill -TERM dbus-broker 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
mkdir -p "$units" "$root/wd"
sc() { systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address="unix:path=/run/systemd/private" "$@"; }
wait_for() { local i; for i in $(seq 1 "${2:-100}"); do [[ -e "$1" ]] && return 0; sleep 0.1; done; echo "timed out: $1" >&2; return 1; }
wait_state() { local i; for i in $(seq 1 100); do sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0; sleep 0.1; done; echo "timed out: $1 -> $2" >&2; sc show "$1" -p ActiveState -p SubState -p Result >&2; return 1; }

# A regular unit with the same name must block transient creation.
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' 'ExecStart=/bin/true' \
    >"$units/taken.service"
ln -s /dev/null "$units/masked-trans.service"

# The manager connects to this bus; the broker's own socket lives outside
# /run so the host's system bus (same path, shared network namespace) cannot
# collide with it inside the test namespace.
cat >"$root/broker.conf" <<EOF
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>system</type>
  <auth>EXTERNAL</auth>
  <servicedir>$root/services</servicedir>
  <policy context="default">
    <allow send_destination="*"/>
    <allow send_type="method_call"/>
    <allow send_type="signal"/>
    <allow receive_sender="*"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF
mkdir -p "$root/services"
# No SystemdService=: the broker asks systemd for dbus-<name>-<id>@<n>.service
printf '%s\n' '[D-BUS Service]' 'Name=org.example.M9Plain' 'Exec=/bin/false' \
    >"$root/services/org.example.M9Plain.service"
# SystemdService= pointing at a unit that does not exist: NoSuchUnit, and at
# a masked unit: UnitMasked (the broker logs "could not be found" / "is masked").
printf '%s\n' '[D-BUS Service]' 'Name=org.example.M9Missing' 'Exec=/bin/false' \
    'SystemdService=m9-missing.service' \
    >"$root/services/org.example.M9Missing.service"
printf '%s\n' '[D-BUS Service]' 'Name=org.example.M9Masked' 'Exec=/bin/false' \
    'SystemdService=masked-trans.service' \
    >"$root/services/org.example.M9Masked.service"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$root/bus"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
test -S /run/systemd/private
# dbus-broker-launch logs to /run/systemd/journal/socket (launcher.c:
# launcher_open_journal); the manager binds a drain socket there when
# journald is absent (daemon.c: manager_setup_journal_drain). Take that
# socket over and capture the datagrams so the broker's activation error
# wording ("could not be found" / "is masked") can be asserted.
# Always take the drain socket over: the manager binds it at startup and
# dbus-broker-launch sends its activation errors there; capturing the
# datagrams is the only way to assert the "could not be found"/"is masked"
# wording. Retry the bind in case a previous run left a stale inode.
rm -f /run/systemd/journal/socket
python3 - "$root/journal.log" <<'EOF' &
import os, socket, sys, time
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
else:
    sys.exit("cannot bind journal socket")
with open(sys.argv[1], "wb") as f:
    while True:
        f.write(s.recv(65536)); f.write(b"\n"); f.flush()
EOF
journal_pid=$!
# Do not proceed until the capture socket is really bound: otherwise the
# manager's drain (or a stale inode) can win the race and the activation
# wording assertions below would read a journal.log that never appears.
for _ in $(seq 1 100); do [[ -S /run/systemd/journal/socket ]] && break; sleep 0.1; done
test -S /run/systemd/journal/socket

if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    batch.service fail 1 ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false \
    2 first.service 1 ExecStart 'a(sasb)' 1 /bin/touch 2 /bin/touch "$root/partial" false \
    invalid.service 0; then
    exit 1
fi
sc start first.service && exit 1
test ! -e "$root/partial"
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    batch.service fail 1 ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false \
    2 first.service 1 ExecStart 'a(sasb)' 1 /bin/touch 2 /bin/touch "$root/retried" false \
    invalid.service 1 ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false
wait_for "$root/retried"

# --- StartTransientUnit through busctl ---------------------------------------
# a(sv) properties: Description, Type=oneshot, RemainAfterExit, Environment,
# ExecStart a(sasb). systemd-run sends mode "fail".
job=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    m9-basic.service fail \
    5 Description s 'm9 basic' Type s oneshot RemainAfterExit b true \
      Environment as 1 M9_VAR=hello \
      ExecStart 'a(sasb)' 1 /bin/sh 3 /bin/sh -c "printf '%s\\n' \"\$M9_VAR\" >$root/basic.out" false \
    0 | awk '{print $2}' | tr -d '"')
test -n "$job"
wait_for "$root/basic.out"
test "$(cat "$root/basic.out")" = hello
wait_state m9-basic.service active
sc show m9-basic.service -p Transient -p Description -p Type -p RemainAfterExit -p FragmentPath -p CollectMode |
    grep -q '^Transient=yes$'
sc show m9-basic.service -p Description | grep -q '^Description=m9 basic$'
sc show m9-basic.service -p Type | grep -q '^Type=oneshot$'
sc show m9-basic.service -p RemainAfterExit | grep -q '^RemainAfterExit=yes$'
sc show m9-basic.service -p FragmentPath | grep -q '^FragmentPath=$'
sc show m9-basic.service -p Environment | grep -q 'M9_VAR=hello'
sc show m9-basic.service -p ExecStart | grep -q '/bin/sh'
sc list-units --all | grep m9-basic.service >/dev/null
# Transient units are not unit files on disk.
if sc list-unit-files | grep m9-basic.service >/dev/null; then
    echo "transient unit must not appear in list-unit-files" >&2
    exit 1
fi
# A second creation with the same name is UnitExists (unit_is_pristine()).
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
      m9-basic.service fail 1 Description s dup 0 >/dev/null 2>"$root/exists.err"; then
    echo "duplicate transient name must fail" >&2
    exit 1
fi
grep -qE 'UnitExists|already loaded or has a fragment' "$root/exists.err"
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
      taken.service fail 1 Description s dup 0 >/dev/null 2>"$root/taken.err"; then
    echo "transient over an existing fragment must fail" >&2
    exit 1
fi
grep -qE 'UnitExists|already loaded or has a fragment' "$root/taken.err"
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
      masked-trans.service fail 1 Description s dup 0 >/dev/null 2>"$root/masked.err"; then
    echo "transient over a masked name must fail" >&2
    exit 1
fi
grep -qE 'UnitExists|UnitMasked|is masked' "$root/masked.err"
# Unknown properties are PropertyReadOnly (bus_unit_set_properties()).
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
      m9-unknown.service fail 1 NoSuchProperty s x 0 >/dev/null 2>"$root/unknown.err"; then
    echo "unknown transient property must fail" >&2
    exit 1
fi
grep -qE 'PropertyReadOnly|Cannot set property NoSuchProperty' "$root/unknown.err"
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
      m9-badtype.service fail 1 Type s bogus 0 >/dev/null 2>"$root/badtype.err"; then
    echo "invalid Type must fail" >&2
    exit 1
fi
grep -q 'Invalid Type setting' "$root/badtype.err"
# A service without ExecStart cannot load: BadUnitSetting, no job is queued.
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
      m9-noexec.service fail 1 Type s oneshot 0 >/dev/null 2>"$root/noexec.err"; then
    echo "transient service without ExecStart must fail" >&2
    exit 1
fi
grep -qE 'BadUnitSetting|bad unit file setting' "$root/noexec.err"
# Invalid unit names / unsupported types are InvalidArgs.
if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
      org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
      m9.slice fail 0 0 >/dev/null 2>&1; then
    echo "slice transient must be rejected" >&2
    exit 1
fi

# ExecStartEx a(sasas) with "no-env-expand" (systemd-run default) and the
# ignore-failure flag; User/Group/WorkingDirectory/StandardError exported.
pw_name=$(getent passwd "$(id -u)" | cut -d: -f1)
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    m9-ex.service fail \
    8 Description s 'm9 ex' Type s exec RemainAfterExit b true User s "$pw_name" \
      WorkingDirectory s "$root/wd" StandardError s null \
      Environment as 1 'M9_DOLLAR=$HOME' \
      ExecStartEx 'a(sasas)' 1 /bin/sh 4 /bin/sh -c "pwd >$root/ex.cwd; printf '%s\\n' \"\$0\" >>$root/ex.cwd; echo hidden >&2" '$M9_DOLLAR' 1 no-env-expand \
    0 >/dev/null
wait_for "$root/ex.cwd"
test "$(sed -n 1p "$root/ex.cwd")" = "$root/wd"
test "$(sed -n 2p "$root/ex.cwd")" = '$M9_DOLLAR'
if grep -q hidden "$root/daemon.log"; then
    echo "StandardError=null must silence the transient's stderr" >&2
    exit 1
fi
sc show m9-ex.service -p User -p WorkingDirectory | grep -q "^User=$pw_name$"
sc show m9-ex.service -p WorkingDirectory | grep -q "^WorkingDirectory=$root/wd$"
# Explicit argv[0] (@ prefix semantics): argv[0] differs from the path.
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    m9-argv0.service fail \
    2 Type s oneshot \
      ExecStart 'a(sasb)' 1 /bin/sh 3 m9-argv0 -c "printf '%s\\n' \"\$0\" >$root/argv0.out" false \
    0 >/dev/null
wait_for "$root/argv0.out"
test "$(cat "$root/argv0.out")" = m9-argv0

# Stop and restart a transient service through the ordinary unit methods.
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    m9-daemon.service fail \
    3 Type s simple RemainAfterExit b false \
      ExecStart 'a(sasb)' 1 /bin/sleep 2 /bin/sleep 300 false \
    0 >/dev/null
wait_state m9-daemon.service active
sc stop m9-daemon.service
wait_state m9-daemon.service inactive
sc start m9-daemon.service
wait_state m9-daemon.service active
sc restart m9-daemon.service
wait_state m9-daemon.service active
sc stop m9-daemon.service
wait_state m9-daemon.service inactive

# CollectMode=inactive-or-failed (systemd-run --wait/--pipe): the unit is
# released once it settles and no client references it; UnitRemoved is sent.
(busctl --address="unix:path=/run/systemd/private" monitor \
    org.freedesktop.systemd1 >"$root/monitor" 2>&1 & echo $! >"$root/monitor.pid")
sleep 0.3
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartTransientUnit 'ssa(sv)a(sa(sv))' -- \
    m9-gc.service fail \
    3 CollectMode s inactive-or-failed Type s oneshot \
      ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false \
    0 >/dev/null
for _ in $(seq 1 100); do
    sc show m9-gc.service -p LoadState | grep -q 'LoadState=not-found' && break
    sleep 0.1
done
sc show m9-gc.service -p LoadState | grep -q 'LoadState=not-found'
# The not-found stub recreated by "show" is not the transient unit: it must
# no longer claim to be transient and must hold no configuration.
sc show m9-gc.service -p Transient | grep -q '^Transient=no$'
if sc list-units --all --no-legend | grep '^● m9-gc.service' | grep -qv 'not-found'; then
    echo "collected transient must be gone from list-units" >&2
    exit 1
fi
sleep 0.3
kill "$(cat "$root/monitor.pid")" 2>/dev/null || true
grep -q 'UnitRemoved' "$root/monitor"
grep -q 'm9-gc.service' "$root/monitor"

# daemon-reload must keep transient configuration intact.
sc daemon-reload
sc show m9-basic.service -p Transient -p ActiveState -p Description | grep -q '^Transient=yes$'
sc show m9-basic.service -p ActiveState | grep -q '^ActiveState=active$'
sc show m9-basic.service -p Description | grep -q '^Description=m9 basic$'
sc stop m9-basic.service
wait_state m9-basic.service inactive

# --- broker on the manager's bus ----------------------------------------------
# systemd-run --wait/--pipe connect through the message bus (run.c:
# connect_bus), so the broker must be up before those cases.
cat >"$root/launch.py" <<'PY'
import os, socket, sys
path = os.environ["DBUS_SYSTEM_BUS_ADDRESS"].split("=", 1)[1]
if os.path.exists(path):
    os.unlink(path)
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(path)
s.listen(128)
fd = s.detach()
if fd != 3:
    os.dup2(fd, 3, inheritable=True)
    os.close(fd)
os.set_inheritable(3, True)
os.environ["LISTEN_FDS"] = "1"
os.environ["LISTEN_PID"] = str(os.getpid())
logfd = os.open(sys.argv[2], os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
os.dup2(logfd, 1); os.dup2(logfd, 2)
os.execv("/usr/bin/dbus-broker-launch",
         ["dbus-broker-launch", "--scope=system", "--config-file", sys.argv[1]])
PY
python3 "$root/launch.py" "$root/broker.conf" "$root/broker.log" &
broker_pid=$!
for _ in $(seq 1 100); do [[ -S "$root/bus" ]] && break; sleep 0.1; done
test -S "$root/bus"
for _ in $(seq 1 100); do
    busctl --no-pager list 2>/dev/null | grep -q org.freedesktop.systemd1 && break
    sleep 0.1
done
busctl --no-pager list | grep -q org.freedesktop.systemd1

# --- systemd-run ---------------------------------------------------------------
# Plain --unit: waits for the start job (bus_wait_for_jobs on the private socket).
systemd-run --unit=m9-run.service -p Description='m9 run' -p RemainAfterExit=yes \
    /bin/sh -c "printf ran >$root/run.out"
wait_for "$root/run.out"
wait_state m9-run.service active
sc show m9-run.service -p Transient | grep -q '^Transient=yes$'
sc show m9-run.service -p Description | grep -q '^Description=m9 run$'
sc stop m9-run.service
# --wait: connects via the bus, watches PropertiesChanged until the unit is
# inactive, and propagates the exit status.
if systemd-run --wait --collect -p Type=oneshot /bin/sh -c 'exit 7'; then
    echo "systemd-run --wait must propagate a failing exit status" >&2
    exit 1
fi
systemd-run --wait --collect /bin/sh -c "printf waited >$root/waited.out"
wait_for "$root/waited.out"
# --pipe: Standard*FileDescriptor properties, output forwarded to the client.
out=$(systemd-run --pipe --collect /bin/echo piped-hello)
test "$out" = piped-hello
# --setenv / --working-directory / --property ExecStartEx no-env-expand default
systemd-run --unit=m9-env.service -p RemainAfterExit=yes --setenv=M9_RUN=runenv \
    --working-directory="$root/wd" /bin/sh -c 'pwd >"$0/pwd.out"; printf "%s\n" "$M9_RUN" >"$0/env.out"' "$root"
wait_for "$root/env.out"
test "$(cat "$root/env.out")" = runenv
test "$(cat "$root/pwd.out")" = "$root/wd"
sc stop m9-env.service

# Expose only this test bus address to activated services.
sc set-environment "DBUS_SYSTEM_BUS_ADDRESS=$DBUS_SYSTEM_BUS_ADDRESS"

# The broker forwards UpdateActivationEnvironment as Manager.SetEnvironment
# (launch/launcher.c: SetActivationEnvironment signal -> SetEnvironment).
busctl --no-pager call org.freedesktop.DBus /org/freedesktop/DBus \
    org.freedesktop.DBus UpdateActivationEnvironment 'a{ss}' 1 M9_ACTIVATED yes
for _ in $(seq 1 50); do sc show-environment | grep -q '^M9_ACTIVATED=yes$' && break; sleep 0.1; done
sc show-environment | grep -q '^M9_ACTIVATED=yes$'
if grep -q 'Updating activation environment failed' "$root/broker.log" "$root/journal.log"; then
    echo "broker must not log an activation environment failure" >&2
    cat "$root/broker.log" "$root/journal.log" >&2
    exit 1
fi

# Activation of a service file without SystemdService=: the broker calls
# LoadUnit("dbus-org.example.M9Plain-<id>@<n>.service") and StartUnit on it.
# The manager must materialise it as a transient Type=dbus service running
# Exec= from the service file; readiness is the bus name appearing.
cat >"$root/owner.py" <<'PY'
import os, sys, time
import dbus
bus = dbus.bus.BusConnection(os.environ["DBUS_SYSTEM_BUS_ADDRESS"])
bus.request_name(sys.argv[1], dbus.bus.NAME_FLAG_DO_NOT_QUEUE)
open(sys.argv[2], "w").write("owned")
time.sleep(300)
PY
printf '%s\n' '[D-BUS Service]' 'Name=org.example.M9Plain' \
    "Exec=/usr/bin/python3 $root/owner.py org.example.M9Plain $root/plain.owned" \
    >"$root/services/org.example.M9Plain.service"
busctl --no-pager call org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus ReloadConfig
# StartServiceByName returns once the name is owned (or fails). Without
# SystemdService= the broker itself builds dbus-<unique>-<escaped>@<n>.service
# and calls StartTransientUnit with ExecStart from Exec=, KillMode=process and
# CollectMode=inactive-or-failed (launch/service.c: service_start_transient_unit);
# the unit is an ordinary Type=simple transient service, not Type=dbus.
busctl --no-pager call org.freedesktop.DBus /org/freedesktop/DBus \
    org.freedesktop.DBus StartServiceByName su org.example.M9Plain 0
wait_for "$root/plain.owned"
busctl --no-pager list | grep -q org.example.M9Plain
plain_unit=$(sc list-units --all --plain --no-legend | awk '/-org\.example\.M9Plain@/ {print $1; exit}')
test -n "$plain_unit"
sc show "$plain_unit" -p LoadState | grep -q '^LoadState=loaded$'
sc show "$plain_unit" -p Transient | grep -q '^Transient=yes$'
sc show "$plain_unit" -p Type | grep -q '^Type=simple$'
sc show "$plain_unit" -p CollectMode | grep -q '^CollectMode=inactive-or-failed$'
sc show "$plain_unit" -p ExecStart | grep -q "$root/owner.py"
sc show "$plain_unit" -p ActiveState | grep -q '^ActiveState=active$'
sc stop "$plain_unit"
wait_state "$plain_unit" inactive

# SystemdService= naming a missing unit: no fallback, NoSuchUnit is reported
# to the caller and logged once as "could not be found".
if busctl --no-pager call org.freedesktop.DBus /org/freedesktop/DBus \
      org.freedesktop.DBus StartServiceByName su org.example.M9Missing 0 >"$root/missing.out" 2>&1; then
    echo "activation of a missing SystemdService= unit must fail" >&2
    exit 1
fi
test ! -e "$root/missing.owned"
grep -q "could not be found" "$root/journal.log"
# SystemdService= naming a masked unit: UnitMasked, logged as "is masked".
if busctl --no-pager call org.freedesktop.DBus /org/freedesktop/DBus \
      org.freedesktop.DBus StartServiceByName su org.example.M9Masked 0 >"$root/masked.out" 2>&1; then
    echo "activation of a masked SystemdService= unit must fail" >&2
    exit 1
fi
grep -q "is masked" "$root/journal.log"

systemd-run --unit=pinned.service --collect /bin/sleep 60
printf '%s\n' '[Unit]' 'Wants=pinned.service' '[Service]' 'ExecStart=/bin/sleep 60' >"$units/holder.service"
sc start holder.service
sc stop pinned.service
test "$(sc show pinned.service -p Transient --value)" = yes
sc stop holder.service
for _ in $(seq 50); do
    [[ "$(sc show pinned.service -p LoadState --value)" == not-found ]] && break
    sleep .1
done
test "$(sc show pinned.service -p LoadState --value)" = not-found
echo "m9-transient OK"
