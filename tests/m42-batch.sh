#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' Type=exec Restart=on-failure RestartSec=50ms 'ExecStart=/bin/sleep 180' >batch@.service
count=${SL_BATCH_WORKERS:-256}
[[ $count =~ ^(128|256|512|1024)$ ]]
echo "nofile_soft=$(ulimit -Sn) nofile_hard=$(ulimit -Hn)"
workers=()
for ((i=1; i<=count; i++)); do workers+=("batch@$i.service"); done
width=$((count/8))
batch() {
    local -a clients=()
    local i
    for ((i=0; i<count; i+=width)); do
        sc "$1" "${workers[@]:i:width}" &
        clients+=("$!")
    done
    wait_clients "${clients[@]}"
    idle
}
boot
begin=$(date +%s%N)
batch start
end=$(date +%s%N)
rss=$(awk '/^VmRSS:/{print $2}' "/proc/$mgr/status")
echo "workers=$count clients=8 start_ms=$(((end-begin)/1000000)) rss_kib=$rss"
sc show -p MainPID --value "${workers[@]:0:16}" >"$root/victims"
mapfile -t victims < <(grep -E '^[1-9][0-9]+$' "$root/victims" | sort -u)
(( ${#victims[@]} == 16 ))
kill -KILL "${victims[@]}"
begin=$(date +%s%N)
sc daemon-reload
end=$(date +%s%N)
echo "reload_ms=$(((end-begin)/1000000))"
for _ in {1..100}; do
    [[ $(sc show "${workers[@]:0:16}" -p NRestarts --value | grep -cx 1) == 16 ]] && break
    sleep .05
done
[[ $(sc show "${workers[@]:0:16}" -p NRestarts --value | grep -cx 1) == 16 ]]
idle
begin=$(date +%s%N)
[[ $(sc show "${workers[@]}" -p ActiveState --value | grep -cx active) == "$count" ]]
end=$(date +%s%N)
echo "query_ms=$(((end-begin)/1000000))"
begin=$(date +%s%N)
batch stop
end=$(date +%s%N)
echo "stop_ms=$(((end-begin)/1000000))"
[[ -z $(cat "/proc/$mgr/task/$mgr/children") ]]
