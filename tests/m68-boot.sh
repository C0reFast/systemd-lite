#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
for kind in Boot Startup; do
    printf '%s\n' '[Service]' Type=oneshot "ExecStart=/bin/sh -c 'echo hit >>/tmp/$kind'" >"$kind.service"
    printf '%s\n' '[Timer]' "On${kind}Sec=400ms" AccuracySec=1ms >"$kind.timer"
done
printf '%s\n' '[Timer]' OnBootSec=60s Unit=Boot.service AccuracySec=1ms >pending.timer
boot
sc start Boot.timer Startup.timer pending.timer
next=$(sc show pending.timer -p NextElapseUSecMonotonic --value)
[[ $next != infinity ]]
for _ in {1..80}; do [[ -s /tmp/Boot && -s /tmp/Startup ]] && break; sleep .05; done
[[ -s /tmp/Boot && -s /tmp/Startup ]]
idle
kill -KILL "$mgr"
wait "$mgr" || :
boot
for _ in {1..80}; do [[ $(wc -l </tmp/Startup) == 2 ]] && break; sleep .05; done
[[ $(wc -l </tmp/Startup) == 2 ]]
[[ $(sc show pending.timer -p NextElapseUSecMonotonic --value) == "$next" ]]
sleep .3
[[ $(wc -l </tmp/Boot) == 1 ]]
# An additional elapsed rule has never been consumed.
echo OnBootSec=100ms >>Boot.timer
sc daemon-reload
for _ in {1..80}; do [[ $(wc -l </tmp/Boot) == 2 ]] && break; sleep .05; done
[[ $(wc -l </tmp/Boot) == 2 ]]
idle
