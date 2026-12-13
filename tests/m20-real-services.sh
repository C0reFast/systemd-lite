#!/usr/bin/env bash
# Debian applications in a private unit search path, with no host services.
set -Eeuo pipefail
source "$(dirname "$0")/require-test-container.sh"
binary=$(realpath "${1:?}")
root=$(mktemp -d)
mkdir -p "$root/units" /run/dbus
cd "$root/units"
for unit in nginx.service apache2.service redis-server.service postgresql@.service mariadb.service cron.service dbus.socket dbus-broker.service; do
    cp -L "/usr/lib/systemd/system/$unit" .
done
# Apache forks into a new session. Its packaged PID path avoids guessing across sessions.
# Leave port 80 to nginx in the shared network namespace.
sed -i 's/^Listen 80$/Listen 8080/' /etc/apache2/ports.conf
sed -i 's/\*:80>/*:8080>/' /etc/apache2/sites-available/000-default.conf
mkdir apache2.service.d
cp /tests/real-services/apache2-pid.conf apache2.service.d/pid.conf
ln -s dbus-broker.service dbus.service
printf '%s\n' '[Unit]' 'Wants=dbus.socket' >multi-user.target
printf '%s\n' '* * * * * root echo $$ >/tmp/sl-cron.pid' >/etc/cron.d/sl-example
chmod 0644 /etc/cron.d/sl-example
"$binary" --test-mode --unit-path="$PWD" >"$root/log" 2>&1 &
mgr=$!
cleanup() {
    local rc=$?
    if ((rc)); then cat "$root/log" >&2; fi
    kill -KILL "$mgr" 2>/dev/null || :
    wait "$mgr" 2>/dev/null || :
    rm -rf "$root"
}
trap cleanup EXIT
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
sc() { timeout 20 systemctl --no-pager --no-ask-password "$@"; }
for _ in {1..100}; do [[ -S /run/systemd/private ]] && break; sleep .05; done
probe() {
    case "$1" in
        nginx|apache2) python3 - "$1" <<'PYTHON'
import http.client
import sys
app = sys.argv[1]
port, server = (80, "nginx") if app == "nginx" else (8080, "Apache")
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
conn.request("GET", "/")
response = conn.getresponse()
assert response.status == 200 and response.getheader("Server", "").startswith(server)
PYTHON
            ;;
        redis-server) [[ $(redis-cli ping) == PONG ]] ;;
        postgresql@17-main) [[ $(runuser -u postgres -- psql -Atc 'select 1') == 1 ]] ;;
        mariadb) [[ $(mariadb -Nse 'select 1') == 1 ]] ;;
        cron) [[ $(cat "/proc/$(sc show cron -p MainPID --value)/comm") == cron ]] ;;
        dbus) busctl --system --no-pager list | grep -F org.freedesktop.systemd1 >/dev/null ;;
    esac
}
apps=(dbus nginx apache2 redis-server postgresql@17-main mariadb cron)
declare -A pids
wait_ready() {
    local app=$1
    for _ in {1..60}; do
        if probe "$app" 2>/dev/null; then break; fi
        sleep .1
    done
    probe "$app"
    sc is-active --quiet "$app.service"
    pids[$app]=$(sc show "$app.service" -p MainPID --value)
    ((pids[$app] > 1))
}
check_live() {
    local app
    for app in "${apps[@]}"; do
        [[ -v pids[$app] ]] || continue
        sc is-active --quiet "$app.service"
        [[ $(sc show "$app.service" -p MainPID --value) == "${pids[$app]}" ]]
        probe "$app"
    done
}

# Activate the broker via its socket, then keep every service running.
for app in "${apps[@]}"; do
    if [[ $app != dbus ]]; then sc start "$app.service"; fi
    wait_ready "$app"
    echo "$app ready (PID ${pids[$app]})"
done
check_live
echo "All seven services healthy together"

for app in "${apps[@]}"; do
    if [[ $(sc show "$app.service" -p CanReload --value) == yes ]]; then
        sc reload "$app.service"
        check_live
        echo "$app reload OK"
    fi
done
for app in redis-server dbus; do
    old=${pids[$app]}
    sc restart "$app.service"
    [[ ! -e /proc/$old ]]
    wait_ready "$app"
    check_live
    echo "$app restart OK"
done

for _ in {1..70}; do [[ -s /tmp/sl-cron.pid ]] && break; sleep 1; done
read -r child </tmp/sl-cron.pid
for _ in {1..50}; do [[ ! -e /proc/$child ]] && break; sleep .1; done
[[ ! -e /proc/$child ]]
check_live
echo "cron task OK"

for app in "${apps[@]:1}"; do
    sc stop "$app.service"
    [[ ! -e /proc/${pids[$app]} ]]
    unset 'pids[$app]'
    check_live
    echo "$app stop OK"
done
