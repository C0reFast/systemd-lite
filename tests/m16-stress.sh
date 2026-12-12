#!/usr/bin/env bash
# Exercise independent clients sharing an ordered prerequisite.
set -Eeuo pipefail
trap 'echo "failure on line $LINENO: $BASH_COMMAND" >&2' ERR
source "$(dirname "$0")/load-test.bash"

cat >prepare.service <<EOF_UNIT
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'echo ready >>$root/runs; touch $root/ready'
ExecStop=/bin/rm $root/ready
EOF_UNIT
cat >worker@.service <<EOF_UNIT
[Unit]
Requires=prepare.service
After=prepare.service
[Service]
Type=exec
ExecStartPre=/bin/test -f $root/ready
ExecStart=/bin/sleep 180
ExecStopPost=/bin/sh -c 'echo %i >>$root/stopped'
EOF_UNIT
workers=(worker@{1..32}.service)
batch() {
    local -a clients=()
    local i
    for ((i=0; i<${#workers[@]}; i+=4)); do
        sc "$1" "${workers[@]:i:4}" &
        clients+=("$!")
    done
    wait_clients "${clients[@]}"
    idle
}
fd_count() {
    local -a fds=(/proc/"$mgr"/fd/*)
    test -d "/proc/$mgr/fd" || return 1
    echo "${#fds[@]}"
}
boot
for round in {1..3}; do
    : >"$root/stopped"
    batch start
    test "$(wc -l <"$root/runs")" = "$round"
    sc show -p MainPID --value "${workers[@]}" >"$root/pids"
    mapfile -t pids < <(grep -E '^[1-9][0-9]*$' "$root/pids" | sort -u)
    test "${#pids[@]}" = "${#workers[@]}"
    for pid in "${pids[@]}"; do
        test "$(<"/proc/$pid/comm")" = sleep
    done
    sc daemon-reload
    sc show -p MainPID --value "${workers[@]}" >"$root/reloaded"
    test "$(cat "$root/pids")" = "$(cat "$root/reloaded")"
    batch stop
    sc stop prepare.service
    idle
    test ! -e "$root/ready"
    test "$(sort -n "$root/stopped")" = "$(seq 32)"
    for pid in "${pids[@]}"; do
        test ! -e "/proc/$pid"
    done
    sc show -p ActiveState --value "${workers[@]}" >"$root/states"
    test "$(grep -cx inactive "$root/states")" = "${#workers[@]}"

    # Allow the last private bus client to disconnect before comparing rounds.
    current=$(fd_count)
    if (( round == 1 )); then
        baseline=$current
    else
        for _ in {1..50}; do
            (( current <= baseline )) && break
            sleep .05
            current=$(fd_count)
        done
        if (( current > baseline )); then
            echo "Round $round: manager fd count grew from $baseline to $current" >&2
            exit 1
        fi
    fi
done
echo 'm16-stress OK'
