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
        nginx|apache2) python3 -c 'import http.client; c=http.client.HTTPConnection("127.0.0.1",80,timeout=2); c.request("GET","/"); assert c.getresponse().status==200' ;;
        redis-server) [[ $(redis-cli ping) == PONG ]] ;;
        postgresql@17-main) [[ $(runuser -u postgres -- psql -Atc 'select 1') == 1 ]] ;;
        mariadb) [[ $(mariadb -Nse 'select 1') == 1 ]] ;;
        cron) [[ $(cat "/proc/$(sc show cron -p MainPID --value)/comm") == cron ]] ;;
        dbus) busctl --system --no-pager list | grep -F org.freedesktop.systemd1 >/dev/null ;;
    esac
}
check() {
    local app=$1 pid
    if [[ $app == dbus ]]; then
        # Connect to the socket first, without explicitly starting its service.
        for _ in {1..60}; do probe dbus 2>/dev/null && break; sleep .1; done
    else
        sc start "$app.service" || return 1
    fi
    sc is-active --quiet "$app.service" || return 1
    pid=$(sc show "$app.service" -p MainPID --value)
    ((pid > 1)) || return 1
    for _ in {1..60}; do probe "$app" 2>/dev/null && break; sleep .1; done
    probe "$app" || return 1
    if [[ $(sc show "$app.service" -p CanReload --value) == yes ]]; then
        sc reload "$app.service" || return 1
        probe "$app" || return 1
    fi
    if [[ $app == dbus || $app == redis-server ]]; then
        sc restart "$app.service" || return 1
        [[ ! -e /proc/$pid ]] || return 1
        pid=$(sc show "$app.service" -p MainPID --value)
        ((pid > 1)) || return 1
        for _ in {1..60}; do probe "$app" 2>/dev/null && break; sleep .1; done
        probe "$app" || return 1
    elif [[ $app == cron ]]; then
        for _ in {1..70}; do [[ -s /tmp/sl-cron.pid ]] && break; sleep 1; done
        [[ -s /tmp/sl-cron.pid ]] || return 1
        local child
        read -r child </tmp/sl-cron.pid || return 1
        for _ in {1..50}; do [[ ! -e /proc/$child ]] && break; sleep .1; done
        [[ ! -e /proc/$child ]] || return 1
    fi
    if [[ $app != dbus ]]; then
        sc stop "$app.service" || return 1
        [[ ! -e /proc/$pid ]] || return 1
    fi
}
failed=0
for app in dbus nginx apache2 redis-server postgresql@17-main mariadb cron; do
    if check "$app"; then
        echo "$app OK"
    else
        echo "$app FAIL" >&2
        sc status "$app" || :
        failed=1
    fi
done
((failed == 0))
