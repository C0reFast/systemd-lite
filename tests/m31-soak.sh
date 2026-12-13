#!/usr/bin/env bash
# Optional soak run, launched only via tests/container-test.sh.
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
duration=${SL_SOAK_SECONDS:-0}
minimum=${SL_SOAK_ROUNDS:-100}
[[ $duration =~ ^[0-9]+$ && $minimum =~ ^[1-9][0-9]*$ ]]
printf '%s\n' '[Unit]' StartLimitIntervalSec=0 '[Service]' Restart=on-failure RestartSec=20ms 'ExecStart=/bin/sleep 600' >worker@.service
workers=(worker@{1..200}.service)
boot
start=$SECONDS
for ((round=1; round<=minimum || SECONDS-start<duration; round++)); do
    sc start "${workers[@]}"
    idle
    victim=${workers[RANDOM % ${#workers[@]}]}
    old=$(sc show "$victim" -p MainPID --value)
    (( old > 1 ))
    kill -KILL "$old"
    for _ in {1..100}; do
        new=$(sc show "$victim" -p MainPID --value)
        if (( new > 1 && new != old )); then break; fi
        sleep .05
    done
    (( new > 1 && new != old ))
    sc daemon-reload
    [[ $(sc show "${workers[@]}" -p ActiveState --value | grep -cx active) == ${#workers[@]} ]]
    sc stop "${workers[@]}"
    idle
    for _ in {1..100}; do
        [[ -z $(cat "/proc/$mgr/task/$mgr/children") ]] && break
        sleep .05
    done
    [[ -z $(cat "/proc/$mgr/task/$mgr/children") ]]
    fds=(/proc/"$mgr"/fd/*)
    rss=$(awk '/^VmRSS:/{print $2}' "/proc/$mgr/status")
    if ((round == 1)); then base=${#fds[@]}; memory=$rss; fi
    echo "round=$round seconds=$((SECONDS-start)) cycles=$((round*200)) fd=${#fds[@]} rss_kib=$rss"
    (( ${#fds[@]} <= base+2 && rss <= memory+16384 ))
    if ((round>=minimum && SECONDS-start<duration)); then sleep 30; fi
done
