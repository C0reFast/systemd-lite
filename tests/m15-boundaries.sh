#!/usr/bin/env bash
# Interactions between service supervision, transactions, triggers and coldplug.
set -Eeuo pipefail
trap 'echo "failure on line $LINENO: $BASH_COMMAND" >&2' ERR
source "$(dirname "$0")/require-test-container.sh"
binary=$(realpath "${1:?}")
root=$(mktemp -d)
mkdir -p "$root/units"
cd "$root/units"
unit() { local name=$1; shift; printf '%s\n' "$@" >"$name"; }
sc() { timeout 8 systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address=unix:path=/run/systemd/private call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager "$@"; }
boot() {
    "$binary" --test-mode --unit-path="$PWD" >>"$root/log" 2>&1 &
    mgr=$!
    for _ in {1..100}; do bc ListJobs >/dev/null 2>&1 && return 0; sleep .05; done
    return 1
}
cleanup() {
    local rc=$?
    if (( rc )); then cat "$root/log" >&2; fi
    kill -KILL "$mgr" 2>/dev/null || :
    wait "$mgr" 2>/dev/null || :
    rm -rf "$root"
}
state() { sc show "$1" -p ActiveState --value; }
await_state() {
    for _ in {1..100}; do [[ $(state "$1") == "$2" ]] && return 0; sleep .05; done
    return 1
}
prop() { sc show "$1" -p "$2" --value; }
fails() {
    local rc=0
    "$@" && return 1 || rc=$?
    (( rc != 124 ))
}
gone() {
    local pid
    pid=$(cat "$1")
    for _ in {1..60}; do
        [[ ! -e /proc/$pid/status ]] && return 0
        grep -q '^State:.*Z' "/proc/$pid/status" && return 0
        sleep .02
    done
    return 1
}
connect() { python3 -c 'import socket,sys; socket.socket(socket.AF_UNIX).connect(sys.argv[1])' "$1"; }
unit fork.service '[Service]' Type=forking PIDFile=/tmp/missing TimeoutStartSec=300ms \
    'ExecStart=/bin/sh -c "sleep 40 & echo $! >/tmp/fork"'
unit fail.service '[Service]' Type=forking 'ExecStart=/bin/sh -c "sleep 40 & echo $! >/tmp/fail; exit 1"'
unit mid.service '[Service]' 'ExecStart=/bin/sh -c "sleep 40 & echo $! >/tmp/mid; sleep .1"' 'ExecStartPost=/bin/sleep .4'
unit pre.service '[Service]' 'ExecStartPre=/bin/sh -c "sleep 40 & echo $! >/tmp/pre"' 'ExecStart=/bin/sleep 40'
boot
trap cleanup EXIT

# Cancel a triggered job while its ordered dependency still owns the start hook.
unit barrier.service '[Service]' Type=oneshot RemainAfterExit=yes TimeoutStartSec=10s \
    'ExecStart=/bin/sh -c "while ! test -f /tmp/permit; do sleep .05; done"'
unit queued.service '[Unit]' Requires=barrier.service After=barrier.service '[Service]' 'ExecStart=/bin/sleep 40'
unit queued.path '[Path]' PathChanged=/tmp/changed
touch /tmp/changed
sc start queued.path
echo first >>/tmp/changed
await_state barrier activating
bc CancelJob u "$(prop queued Job)"
test "$(prop queued.path SubState)" = waiting
touch /tmp/permit
await_state barrier active
test "$(state queued)" = inactive
echo next >>/tmp/changed
await_state queued active
sc stop queued.path queued barrier

# Clearing a queued socket activation must allow the pending connection to retry.
rm /tmp/permit
unit pending.socket '[Socket]' ListenStream=/tmp/pending
unit pending.service '[Unit]' Requires=barrier.service After=barrier.service '[Service]' 'ExecStart=/bin/sleep 40'
sc start pending.socket
connect /tmp/pending
await_state barrier activating
bc ClearJobs
touch /tmp/permit
await_state pending active
sc stop pending.socket pending barrier

# A restart has begun once the old instance stops, even if a prerequisite
# blocks the second half. CancelJob must preserve the original job.
sc start queued
sc --job-mode=ignore-dependencies stop barrier
[[ $(state queued) == active ]]
rm /tmp/permit
sc restart --no-block queued
await_state barrier activating
restart_id=$(prop queued Job)
bc CancelJob u "$restart_id"
test "$(prop queued Job)" = "$restart_id"
touch /tmp/permit
await_state queued active
sc stop queued barrier

# A timer suspended by a queued start must still honor later deadlines after cancellation.
rm /tmp/permit
unit delayed.service '[Unit]' Requires=barrier.service After=barrier.service '[Service]' 'ExecStart=/bin/sleep 40'
ln -s delayed.service alias-delay.service
unit delayed.timer '[Timer]' Unit=alias-delay.service OnActiveSec=100ms OnActiveSec=1500ms AccuracySec=1ms
sc start --no-block delayed.service
await_state barrier activating
sc start delayed.timer
for _ in {1..60}; do [[ $(prop delayed.timer SubState) == running ]] && break; sleep .02; done
test "$(prop delayed.timer SubState)" = running
bc CancelJob u "$(prop delayed Job)"
test "$(prop delayed.timer SubState)" = waiting
touch /tmp/permit
await_state delayed active
test "$(prop delayed TriggeredBy)" = delayed.timer
test "$(prop delayed.timer Triggers)" = delayed.service
sc stop delayed.timer delayed.service barrier

# ClearJobs must leave an executing hook alone and cancel the ordered stop behind it.
unit hold.service '[Service]' 'ExecStart=/bin/sleep 40'
unit firststop.service '[Unit]' PartOf=hold.service After=hold.service '[Service]' 'ExecStart=/bin/sleep 40' \
    'ExecStop=/bin/sh -c "while ! test -f /tmp/finish; do sleep .05; done"' TimeoutStopSec=10s
sc start hold firststop
sc stop --no-block hold
await_state firststop deactivating
[[ $(bc ListJobs) == *'"hold.service" "stop" "waiting"'* ]]
bc ClearJobs
test -z "$(prop hold Job)"
test "$(state firststop)" = deactivating
touch /tmp/finish
await_state firststop inactive
test "$(state hold)" = active

# An implicit PartOf restart is already running once the member enters ExecStop.
rm /tmp/finish
sc start firststop
old_member=$(prop firststop MainPID)
old_parent=$(prop hold MainPID)
sc restart --no-block hold
await_state firststop deactivating
sc daemon-reload
jobs=$(bc ListJobs)
[[ $jobs == *'"firststop.service" "restart" "running"'* && $jobs == *'"hold.service" "restart" "waiting"'* ]]
member_job=$(prop firststop Job)
bc ClearJobs
test -z "$(prop hold Job)"
test "$(prop firststop Job)" = "$member_job"
touch /tmp/finish
await_state firststop active
test "$(prop firststop MainPID)" != "$old_member"
test "$(prop hold MainPID)" = "$old_parent"
sc stop hold

for name in fork fail; do
    fails sc start "$name"
    gone "/tmp/$name"
done
sc start mid
gone /tmp/mid
sc start pre
sc stop pre
gone /tmp/pre

# A synchronous stop hook may have work left after it terminates the main process.
unit drain.service '[Service]' 'ExecStart=/bin/sh -c "sleep 40 & echo $! >/tmp/drain-child; exec sleep 40"' \
    'ExecStartPost=/bin/sh -c "while ! test -s /tmp/drain-child; do sleep .02; done"' TimeoutStartSec=3s \
    'ExecStop=/bin/sh -c "kill $(cat /tmp/drain-pid); sleep .3; touch /tmp/drained"' \
    'ExecStopPost=/bin/test -f /tmp/drained'
sc start drain
prop drain MainPID >/tmp/drain-pid
sc stop drain
test -f /tmp/drained
test "$(prop drain Result)" = success
gone /tmp/drain-child

# A signal that kills the stop hook itself must fail the command chain.
unit interrupted.service '[Service]' 'ExecStart=/bin/sleep 40' \
    'ExecStop=/bin/sh -c "kill -TERM $$$$"' 'ExecStop=/bin/touch /tmp/unexpected-stop'
sc start interrupted
fails sc stop interrupted
test "$(prop interrupted Result)" = signal
test ! -e /tmp/unexpected-stop

# A hook timeout still requires the initial termination signal.
unit slowstop.service '[Service]' 'ExecStart=/bin/sleep 40' 'ExecStop=/bin/sleep 40' \
    TimeoutStopSec=300ms SendSIGKILL=no 'ExecStopPost=/bin/touch /tmp/slowstop-post'
sc start slowstop
prop slowstop MainPID >/tmp/slowstop-pid
fails sc stop slowstop
test "$(prop slowstop Result)" = timeout
test -f /tmp/slowstop-post
gone /tmp/slowstop-pid

# A timed-out reload owns a separate process group. Only the service should survive.
unit reloadtree.service '[Service]' 'ExecStart=/bin/sleep 40' TimeoutStartSec=400ms \
    'ExecReload=/bin/sh -c "sleep 40 & echo $! >/tmp/reload-child; wait"'
sc start reloadtree
original=$(prop reloadtree MainPID)
fails sc reload reloadtree
test "$(prop reloadtree ReloadResult)" = timeout
test "$(prop reloadtree MainPID)" = "$original"
kill -0 "$original"
gone /tmp/reload-child
sc stop reloadtree

unit port.socket '[Socket]' ListenStream=/tmp/port RemoveOnStop=yes 'ExecStartPost=/bin/sleep 1' 'ExecStopPre=/bin/sleep .6'
unit port.service '[Service]' Sockets=port.socket 'ExecStart=/bin/sleep 40'
sc start --no-block port.socket
await_state port.socket activating
test -S /tmp/port
sc daemon-reload
await_state port.socket active
connect /tmp/port
await_state port active
sc stop port.socket port
unit late.socket '[Socket]' ListenStream=/tmp/late RemoveOnStop=yes 'ExecStopPre=/bin/sleep .6'
unit late.service '[Service]' Sockets=late.socket 'ExecStart=/bin/sleep 40'
sc start late.socket
sc stop --no-block late.socket
await_state late.socket deactivating
connect /tmp/late
await_state late.socket inactive
test "$(state late)" = inactive

unit parent.service '[Service]' 'ExecStart=/bin/sleep 40' 'ExecStop=/bin/sh -c "sleep .3; echo parent >>/tmp/order"'
unit child.service '[Unit]' PartOf=parent.service Before=parent.service '[Service]' 'ExecStart=/bin/sleep 40' 'ExecStop=/bin/sh -c "echo child >>/tmp/order"'
sc start parent child
sc stop parent
await_state child inactive
test "$(cat /tmp/order)" = $'parent\nchild'

# A cyclic ordering must fail before it leaves a partial stop transaction.
sc start parent child
sed -i '/Before=/a After=parent.service' child.service
sc daemon-reload
fails sc stop parent
test "$(state parent)" = active
test "$(state child)" = active
sed -i '/After=/d' child.service
sc daemon-reload
sc stop parent

# Two pending stops can acquire a cycle while the third unit is stopping.
unit first.service '[Unit]' Before=second.service '[Service]' 'ExecStart=/bin/sleep 40'
unit second.service '[Unit]' PartOf=first.service Before=last.service '[Service]' 'ExecStart=/bin/sleep 40'
unit last.service '[Unit]' PartOf=first.service '[Service]' 'ExecStart=/bin/sleep 40' \
    'ExecStop=/bin/sh -c "while test ! -e /tmp/release; do sleep .05; done"'
sc start first second last
sc stop --no-block first
await_state last deactivating
sed -i '/Before=/a After=second.service' first.service
sc daemon-reload
touch /tmp/release
await_state last inactive
test -z "$(prop first Job)"
test "$(state first)" = active
test "$(state second)" = active
sed -i '/After=/d' first.service
sc daemon-reload
sc stop first
await_state second inactive

unit again.service '[Service]' 'ExecStart=/bin/sleep 40' 'ExecReload=/bin/sh -c "sleep .6; exit 1"' ExecStop=/bin/touch\ /tmp/stopped
sc start again
sc reload --no-block again
await_state again reloading
sc start again
await_state again active
test "$(prop again ReloadResult)" = exit-code
sc reload --no-block again
await_state again reloading
sc restart again
test -f /tmp/stopped

unit tick.service '[Service]' 'ExecStart=/bin/sleep 40'
unit tick.timer '[Timer]' OnActiveSec=100ms OnActiveSec=300ms AccuracySec=1ms
sc start tick.service
sc start tick.timer
sleep .5
sc stop tick.service
sleep .2
test "$(state tick)" = inactive
test "$(prop tick.timer SubState)" = elapsed
# Reload must preserve deadlines consumed while the target was busy.
sc daemon-reload
sleep .2
test "$(state tick)" = inactive
test "$(prop tick.timer SubState)" = elapsed
# An explicit restart creates a new activation with fresh deadlines.
sc restart tick.timer
await_state tick active
sc stop tick.timer tick.service
unit relative.timer '[Timer]' OnUnitActiveSec=200ms AccuracySec=1ms RemainAfterElapse=no
unit relative.service '[Service]' Type=oneshot 'ExecStart=/bin/sh -c "echo x >>/tmp/runs"'
sc start relative.timer
sc start relative.service
sleep .55
test "$(wc -l </tmp/runs)" -ge 2
sc stop relative.timer
unit cycle.path '[Path]' PathChanged=/tmp/edge
unit cycle.service '[Unit]' Requires=other.service After=other.service '[Service]' ExecStart=/bin/true
unit other.service '[Unit]' After=cycle.service '[Service]' ExecStart=/bin/true
sc start cycle.path
touch /tmp/edge
for _ in {1..80}; do grep -q 'cycle.service: cannot order' "$root/log" && break; sleep .02; done
grep -q 'cycle.service: cannot order' "$root/log"
test "$(prop cycle.path SubState)" = waiting

unit real.service '[Service]' 'ExecStart=/bin/sleep 40' '[Install]' Alias=extra.service
test "$(prop extra LoadState)" = not-found
bc EnableUnitFiles asbb 1 real.service false false
sc daemon-reload
sc start extra
sc list-units --all --plain --no-legend >"$root/list"
if grep -q '^extra.service ' "$root/list"; then exit 1; fi
test "$(prop extra Id)" = real.service
mkdir nested
unit nested/ext@.service '[Service]' 'ExecStart=/bin/sleep 40' '[Install]' DefaultInstance=blue WantedBy=test.target
bc EnableUnitFiles asbb 1 "$PWD/nested/ext@.service" false false
test -L test.target.wants/ext@blue.service
sc start ext@blue
unit job@.service '[Service]' ExecStart=/bin/true
test "$(prop job@one FragmentPath)" = "$PWD/job@.service"
unit job@one.service '[Service]' ExecStart=/bin/false
test "$(prop job@one NeedDaemonReload)" = yes
unit history.service '[Service]' 'ExecStart=/bin/sh -c "sleep .1; exit 7"'
sc start history
await_state history failed
prop history ExecStart | grep -E 'code=exited.*status=7'

unit once.service '[Service]' Type=oneshot RemainAfterExit=yes 'ExecStart=/bin/sh -c "echo x >>/tmp/once"'
for name in adopted deadline; do
    unit "$name.service" '[Service]' 'ExecStart=/bin/sh -c "trap : TERM; while true; do sleep 1; done"' \
        'ExecReload=/bin/sleep 10' TimeoutStopSec=2s
done
sc start once adopted deadline
prop adopted MainPID >/tmp/adopted
sleep .2
sc stop --no-block deadline
await_state deadline deactivating
sleep 1.35
kill -KILL "$mgr"; wait "$mgr" || :
boot
sleep 1.2
test "$(state deadline)" = failed
sc start once
test "$(wc -l </tmp/once)" = 1
sc reload --no-block adopted
await_state adopted reloading
fails sc stop adopted
test "$(prop adopted Result)" = timeout
gone /tmp/adopted
echo 'm15-boundaries OK'
