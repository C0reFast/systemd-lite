#!/usr/bin/env bash
set -euo pipefail
source /tests/require-test-container.sh
if (( $# )); then
    for _ in {1..100}; do
        if [[ -S /dev/log ]] && systemctl is-active --quiet systemd-journald.socket; then break; fi
        sleep .1
    done
    systemctl is-active --quiet systemd-journald.socket
    systemctl is-active --quiet systemd-journald-dev-log.socket
    logger -t sl-real "check-$1"
    for _ in {1..100}; do
        if journalctl -t sl-real -o cat | grep -Fx "check-$1"; then
            systemctl is-active --quiet systemd-journald.service
            exit 0
        fi
        sleep .1
    done
    exit 1
fi

mkdir -p /tmp/units
cd /tmp/units
cat >systemd-journald.socket <<'UNIT'
[Socket]
ListenDatagram=/run/systemd/journal/socket
ListenStream=/run/systemd/journal/stdout
SocketMode=0666
PassCredentials=yes
UNIT
cat >systemd-journald-dev-log.socket <<'UNIT'
[Socket]
ListenDatagram=/run/systemd/journal/dev-log
Symlinks=/dev/log
SocketMode=0666
PassCredentials=yes
Service=systemd-journald.service
UNIT
cat >systemd-journald.service <<'UNIT'
[Service]
Type=notify
Sockets=systemd-journald.socket systemd-journald-dev-log.socket
ExecStart=/usr/lib/systemd/systemd-journald
UNIT
printf '%s\n' '[Unit]' 'Wants=systemd-journald.socket systemd-journald-dev-log.socket' >multi-user.target
exec /sl --unit-path="$PWD"
