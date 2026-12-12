# Shared setup for the load and concurrency suites.
source "$(dirname "$0")/require-test-container.sh"
binary=$(realpath "${1:?}")
root=$(mktemp -d)
mkdir "$root/units"
cd "$root/units"

sc() { timeout 20 systemctl --no-pager --no-ask-password "$@"; }
bc() {
    timeout 10 busctl --address=unix:path=/run/systemd/private call org.freedesktop.systemd1 \
        /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager "$@"
}
cleanup() {
    local rc=$?
    if (( rc )); then
        bc ListJobs >&2 || :
        tail -80 "$root/log" >&2 || :
    fi
    kill -KILL "$mgr" 2>/dev/null || :
    wait "$mgr" 2>/dev/null || :
}
boot() {
    "$binary" --test-mode --unit-path="$PWD" >"$root/log" 2>&1 &
    mgr=$!
    trap cleanup EXIT
    for _ in {1..100}; do
        bc ListJobs >/dev/null 2>&1 && return 0
        sleep .05
    done
    return 1
}
wait_clients() {
    local pid rc=0
    for pid in "$@"; do
        wait "$pid" || rc=$?
    done
    return "$rc"
}
idle() {
    local jobs
    for _ in {1..100}; do
        jobs=$(bc ListJobs) || return 1
        [[ $jobs == 'a(usssoo) 0' ]] && return 0
        sleep .05
    done
    echo "Jobs still pending: $jobs" >&2
    return 1
}
