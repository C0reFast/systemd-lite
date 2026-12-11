#!/usr/bin/env bash
# Interactions between service supervision, transactions, triggers and coldplug.
set -Eeuo pipefail
trap 'echo "failure on line $LINENO: $BASH_COMMAND" >&2' ERR
source "$(dirname "$0")/require-test-container.sh"
binary=$(realpath "${1:?}")
root=$(mktemp -d)
mkdir -p "$root/units" "$root/inbox/one"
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
unit post.service '[Service]' 'Type=oneshot' 'ExecStart=/bin/true' 'ExecStartPost=/bin/true'
unit failpost.service '[Service]' "ExecStart=/bin/sh -c 'echo \$\$ >$root/main; exec sleep 60'" \
    "ExecStartPost=/bin/sh -c 'while test ! -e $root/main; do sleep .05; done; exit 1'"
unit notify.service '[Service]' 'Type=notify' 'NotifyAccess=all' "ExecStart=/bin/sh -c 'systemd-notify --ready; exec sleep 60'" "ExecStartPost=/usr/bin/touch $root/ready"
unit guarded.socket '[Unit]' "ConditionPathExists=$root/missing" '[Socket]' "ListenStream=$root/guarded"
unit guarded.service '[Service]' 'ExecStart=/bin/true'
unit idle.socket '[Socket]' "ListenStream=$root/socket" 'SocketMode=0600' 'RemoveOnStop=yes'
cp guarded.service idle.service
unit glob.path '[Path]' "PathExistsGlob=$root/inbox/*/*.ready"
unit glob.service '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' 'ExecStart=/bin/true'
unit a.service '[Unit]' 'Conflicts=b.service' '[Service]' 'ExecStart=/bin/sleep 60'
unit b.service '[Service]' 'ExecStart=/bin/sleep 60'
unit middle.service '[Unit]' 'PartOf=b.service' '[Service]' 'ExecStart=/bin/sleep 60'
unit leaf.service '[Unit]' 'PartOf=middle.service' '[Service]' 'ExecStart=/bin/sleep 60'
unit cleanup.service '[Service]' 'ExecStart=/bin/sleep 60' "ExecStopPost=/bin/sh -c 'echo x >>$root/clean'"
unit fork.service '[Service]' 'Type=forking' "PIDFile=$root/kid" "ExecStart=/bin/sh -c 'sleep .5 & echo \$! >$root/kid'"
unit slow.service '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'touch $root/blocked; while test ! -e $root/go; do sleep .05; done'"
unit canceled.service '[Unit]' 'Requires=slow.service' 'After=slow.service' '[Service]' "ExecStart=/usr/bin/touch $root/canceled"
unit worker@blue.service '[Service]' 'ExecStart=/bin/sleep 60'
unit limit.service '[Unit]' 'StartLimitBurst=1' 'StartLimitIntervalSec=2min' '[Service]' 'Restart=on-failure' 'RestartSec=20ms' 'ExecStart=/bin/false'
unit tick.timer '[Timer]' 'OnActiveSec=50ms' 'OnUnitInactiveSec=100ms' 'AccuracySec=1ms'
unit tick.service '[Service]' 'Type=oneshot' "ExecStart=/bin/sh -c 'echo tick >>$root/ticks; while test ! -e $root/release; do sleep .05; done'"
boot
trap cleanup EXIT
sc start post.service
test "$(state post.service)" = inactive
if sc start failpost.service; then exit 1; fi
test ! -d "/proc/$(cat "$root/main")"
sc start notify.service
test -f "$root/ready"
sc start guarded.socket
test "$(state guarded.socket)" = inactive
test ! -S "$root/guarded"
sc start idle.socket
sc stop idle.socket
sed -i '/SocketMode=/d' idle.socket
sc daemon-reload
sc start idle.socket
test "$(stat -c %a "$root/socket")" = 666
sc stop idle.socket
sc start glob.path
touch "$root/inbox/one/x.ready"
await_state glob.service active
sc start a.service
sc start b.service
await_state a.service inactive
sc start middle.service leaf.service
sc stop b.service
await_state leaf.service inactive
sc start fork.service
await_state fork.service inactive
job=$(bc StartUnit ss canceled.service replace | sed -E 's|.*job/([0-9]+).*|\1|')
for _ in {1..100}; do test -e "$root/blocked" && break; sleep .05; done
test -e "$root/blocked"
bc CancelJob u "$job"
touch "$root/go"
await_state slow.service inactive
sleep .2
test ! -e "$root/canceled"
sc start worker@blue.service
sc list-units --state=running --no-legend 'worker*' | grep worker@blue.service
sc list-unit-files --no-legend 'worker*' | grep worker@blue.service
sc start limit.service
await_state limit.service failed
sc reset-failed limit.service
test "$(sc show limit.service -p NRestarts --value)" = 0
sc start limit.service
await_state limit.service failed
test "$(sc show limit.service -p NRestarts --value)" = 1
sc start tick.timer
for _ in {1..100}; do test -s "$root/ticks" && break; sleep .05; done
test -s "$root/ticks"
stamp=$(sc show tick.timer -p LastTriggerUSecMonotonic --value)
sleep .4
test "$(sc show tick.timer -p LastTriggerUSecMonotonic --value)" = "$stamp"
touch "$root/release"
for _ in {1..100}; do [[ $(wc -l <"$root/ticks") -ge 2 ]] && break; sleep .05; done
test "$(wc -l <"$root/ticks")" -ge 2
sc stop tick.timer
sc start cleanup.service
sc stop cleanup.service
test "$(wc -l <"$root/clean")" = 1
kill -TERM "$mgr"; wait "$mgr"
boot
test "$(state idle.socket)" = inactive
test ! -S "$root/socket"
sleep .3
test "$(wc -l <"$root/clean")" = 1
