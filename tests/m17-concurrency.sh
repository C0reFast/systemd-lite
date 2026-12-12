#!/usr/bin/env bash
# Keep each hook blocked until all clients have received a job path.
set -Eeuo pipefail
trap 'echo "failure on line $LINENO: $BASH_COMMAND" >&2' ERR
source "$(dirname "$0")/load-test.bash"

cat >"$root/hook" <<'EOF_HOOK'
set -eu
cd "$1"
echo "$2" >>events
touch "$2.entered"
while test ! -e "$2.release"; do sleep .05; done
EOF_HOOK
cat >shared.service <<EOF_UNIT
[Service]
Type=exec
ExecStartPre=/bin/sh $root/hook $root start
ExecStart=/bin/sleep 180
ExecReload=/bin/sh $root/hook $root reload
ExecStop=/bin/sh $root/hook $root stop
TimeoutSec=30s
EOF_UNIT

prop() { sc show shared.service -p "$1" --value; }
entered() {
    for _ in {1..200}; do
        [[ -e $root/$1.entered ]] && return 0
        sleep .05
    done
    echo "Timed out waiting for $1 hook" >&2
    return 1
}
burst() {
    local method=$1 i
    local -a clients=()
    for i in {1..16}; do
        bc "$method" ss shared.service replace >"$root/reply.$i" &
        clients+=("$!")
    done
    wait_clients "${clients[@]}"
    # Every call must return the same live job, including late arrivals.
    reply=$(<"$root/reply.1")
    [[ $reply == 'o "'*'"' ]]
    for i in {2..16}; do
        test "$(<"$root/reply.$i")" = "$reply"
    done
    jobs=$(bc ListJobs)
    [[ $jobs == 'a(usssoo) 1 '* && $jobs == *"${reply#o }"* ]]
}

boot
burst StartUnit
entered start
test "$(prop ActiveState)" = activating
touch "$root/start.release"
idle
test "$(prop ActiveState)" = active
first=$(prop MainPID)
test "$first" -gt 0

burst ReloadUnit
entered reload
test "$(prop ActiveState)" = reloading
# Readers and daemon-reload must not displace the in-flight reload.
readers=()
for i in {1..8}; do
    prop MainPID >"$root/read.$i" &
    readers+=("$!")
done
sc daemon-reload
wait_clients "${readers[@]}"
for i in {1..8}; do
    test "$(<"$root/read.$i")" = "$first"
done
touch "$root/reload.release"
idle
test "$(prop MainPID)" = "$first"
test "$(prop ReloadResult)" = success

burst StopUnit
entered stop
test "$(prop ActiveState)" = deactivating
stop_job=$reply
# Replace the stop job while ExecStop still owns the old process.
burst StartUnit
test "$reply" != "$stop_job"
test "$(prop MainPID)" = "$first"
test "$(cat "$root/events")" = $'start\nreload\nstop'
touch "$root/stop.release"
idle
test "$(prop ActiveState)" = active
second=$(prop MainPID)
test "$second" -gt 0
test "$second" != "$first"
test ! -e "/proc/$first"
sc stop shared.service
idle
test "$(prop ActiveState)" = inactive
test ! -e "/proc/$second"
test "$(cat "$root/events")" = $'start\nreload\nstop\nstart\nstop'
echo 'm17-concurrency OK'
