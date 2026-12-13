#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
boot
systemd-run --unit=observe --path-property=PathExists=/tmp/wake /bin/sh -c 'rm /tmp/wake && touch /tmp/seen'
systemd-run --unit=serve --socket-property=ListenStream=/tmp/sl.sock /bin/sh -c 'echo "$LISTEN_FDS" >/tmp/fds; exec sleep 60'
idle
[[ ! -e /tmp/seen && ! -e /tmp/fds && -S /tmp/sl.sock ]]
touch /tmp/wake
python3 -c 'import socket; s=socket.socket(socket.AF_UNIX); s.connect("/tmp/sl.sock")'
for _ in {1..100}; do [[ -s /tmp/fds && -f /tmp/seen ]] && break; sleep .05; done
[[ -f /tmp/seen && $(cat /tmp/fds) == 1 ]]
bc RefUnit s observe.path
sc stop observe.path serve.socket serve.service
idle
