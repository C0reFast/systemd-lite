#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
# A small manager budget reproduces descriptor exhaustion without hundreds of children.
ulimit -Sn 64
printf '%s\n' '[Service]' Type=exec 'ExecStart=/bin/sleep 90' >child@.service
workers=(child@{1..64}.service)
boot
sc start "${workers[@]}"
idle
[[ $(sc show child@1 -p LimitNOFILESoft --value) == 64 ]]
pid=$(sc show child@1 -p MainPID --value)
[[ $(awk '/^Max open files/{print $4}' "/proc/$pid/limits") == 64 ]]
fds=(/proc/"$mgr"/fd/*)
# At most one child watcher per worker after successful exec.
(( ${#fds[@]} <= 64+24 ))
sc daemon-reload
sc stop "${workers[@]}"
idle
