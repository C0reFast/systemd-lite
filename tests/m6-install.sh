#!/usr/bin/env bash
# M6 black-box: unit enable/disable over the real Manager D-Bus API, and
# Sockets= ordering/fd inheritance for a service started directly.
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

mkdir -p /run/systemd/system

binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    [[ -n "${daemon_pid:-}" ]] && kill "$daemon_pid" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
mkdir -p "$units"

printf '%s\n' \
    '[Unit]' 'Description=install demo' \
    '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    'ExecStart=/bin/true' \
    '[Install]' 'WantedBy=multi-user.target' \
    >"$units/install-demo.service"
printf '%s\n' '[Unit]' 'Description=multi user' >"$units/multi-user.target"
ln -s multi-user.target "$units/default.target"

printf '%s\n' '[Socket]' 'ListenStream=127.0.0.1:4712' 'Accept=no' \
    >"$units/echo.socket"
printf '%s\n' \
    '[Unit]' 'Description=socket activated echo' \
    '[Service]' 'Type=simple' 'Sockets=echo.socket' \
    "ExecStart=/bin/sh -c 'test \"\$LISTEN_PID\" = \$\$; test \"\$LISTEN_FDS\" -ge 1; exec $root/echo-server'" \
    >"$units/echo.service"
cat >"$root/echo-server" <<EOF
#!/usr/bin/python3
import socket
s = socket.socket(fileno=3)
while True:
    conn, _ = s.accept()
    conn.sendall(b"hello-from-sockets-setting\n")
    conn.close()
    open("$root/served", "w").write("served")
EOF
chmod +x "$root/echo-server"

mkdir -p "$root/vendor/multi-user.target.wants"
ln -s "$units/install-demo.service" "$root/vendor/multi-user.target.wants/install-demo.service"
printf '%s\n' 'Alias=demo-alias.service' 'Also=companion.service' >>"$units/install-demo.service"
printf '%s\n' '[Service]' 'ExecStart=/bin/true' '[Install]' 'WantedBy=multi-user.target' >"$units/companion.service"
"$binary" --test-mode --unit-path="$units" --unit-path="$root/vendor" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do
    [[ -S /run/systemd/private ]] && break
    sleep 0.1
done
test -S /run/systemd/private

sc() { systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address="unix:path=/run/systemd/private" "$@"; }

printf '%s\n' '[Service]' 'ExecStart=/bin/true' '[Install]' \
    'Alias=alias@%i.service' 'WantedBy=multi-user.target' >"$root/vendor/w@.service"
sc enable w@a.service w@b.service
sc disable w@a.service
test ! -L "$units/alias@a.service"
test ! -L "$units/multi-user.target.wants/w@a.service"
test -L "$units/alias@b.service"
test -L "$units/multi-user.target.wants/w@b.service"
test "$(sc is-enabled w@a.service || true)" = disabled
test "$(sc is-enabled w@b.service)" = enabled

sc enable install-demo.service
test -L "$units/multi-user.target.wants/install-demo.service"
test "$(sc is-enabled install-demo.service || true)" = enabled
test -L "$units/demo-alias.service"
test -L "$units/multi-user.target.wants/companion.service"
sc disable install-demo.service
test ! -e "$units/multi-user.target.wants/install-demo.service"
test -L "$root/vendor/multi-user.target.wants/install-demo.service"
test ! -L "$units/demo-alias.service"
test ! -L "$units/multi-user.target.wants/companion.service"
rm "$root/vendor/multi-user.target.wants/install-demo.service"
test "$(sc is-enabled install-demo.service || true)" = disabled

bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager EnableUnitFiles asbb 1 install-demo.service false false \
   >"$root/enable.out"
grep -q 'true' "$root/enable.out"
grep -q '"symlink"' "$root/enable.out"
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
   org.freedesktop.systemd1.Manager DisableUnitFiles asb 1 install-demo.service false \
   >"$root/disable.out"
grep -q '"unlink"' "$root/disable.out"

# Sockets= pulls the socket in and orders the service after it, even when
# the service is started directly rather than by incoming traffic.
sc start echo.service
for _ in $(seq 1 100); do
    [[ -f "$root/served" ]] && break
    sleep 0.1
done
answer=$(python3 -c '
import socket
c = socket.create_connection(("127.0.0.1", 4712), timeout=10)
print(c.recv(100).decode().strip())
c.close()')
test "$answer" = hello-from-sockets-setting
sc show echo.service -p After | grep -q 'echo.socket'
sc show echo.socket -p ActiveState | grep -q 'ActiveState=active'

echo "m6-install OK"
