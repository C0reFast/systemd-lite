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

prop() { sc show "$1" -p "$2" --value; }
fails() {
    local rc=0
    sc "$@" && return 1 || rc=$?
    (( rc != 124 ))
}
unit base@.service '[Service]' 'ExecStart=/bin/sleep 60'
unit later@.service '[Unit]' 'Requires=base@%i.service' 'After=base@%i.service' '[Service]' 'ExecStart=/bin/sleep 60'
ln -s /dev/null masked@.service
unit live.service '[Service]' 'ExecStart=/bin/sleep 60'
ln -s live.service alias.service
unit badready.service '[Service]' Type=notify ExecStart=/bin/true
unit nopid.service '[Service]' Type=forking "PIDFile=$root/absent" TimeoutStartSec=300ms ExecStart=/bin/true
unit latepid.service '[Service]' Type=forking "PIDFile=$root/late" TimeoutStartSec=3s \
    "ExecStart=/bin/sh -c 'sleep 60 & p=\$!; (sleep .2; echo \$p >$root/late) &'"
unit pre.service '[Service]' ExecStartPre=/bin/false ExecStart=/bin/true "ExecStopPost=/usr/bin/touch $root/pre"
unit optional.service '[Service]' Type=oneshot ExecStartPre=-/absent ExecStart=/bin/true "ExecStopPost=/usr/bin/touch $root/post"
unit badcondition.service '[Service]' ExecCondition=/absent ExecStart=/bin/true
unit hooks.service '[Service]' Type=oneshot RemainAfterExit=yes ExecStart=/bin/true ExecStop=/bin/false \
    "ExecStop=/usr/bin/touch $root/wrong" "ExecStopPost=/bin/sh -c 'exit 8'" "ExecStopPost=/usr/bin/touch $root/wrong"
unit burst.service '[Unit]' StartLimitBurst=1 StartLimitIntervalSec=1min '[Service]' Type=oneshot ExecStart=/bin/true
unit env.service '[Service]' Type=oneshot Environment=SECRET=old UnsetEnvironment=SECRET 'ExecStart=/bin/test -z "${SECRET}"'
unit empty.path '[Path]' "DirectoryNotEmpty=$root/new/dir" MakeDirectory=yes
cp guarded.service empty.service
unit retry.service '[Unit]' StartLimitBurst=2 '[Service]' Type=notify TimeoutStartSec=200ms Restart=on-failure RestartSec=20ms 'ExecStart=/bin/sleep 60'
unit steady.timer '[Timer]' OnActiveSec=50ms OnUnitActiveSec=100ms AccuracySec=1ms
cp live.service steady.service
unit "$root/outside.service" '[Service]' ExecStart=/bin/true '[Install]' WantedBy=multi-user.target
unit custom.target '[Unit]' Description=custom
ln -s custom.target default.target
sc daemon-reload
test "$(bc ListUnitsByNames as 0)" = 'a(ssssssouso) 0'
test "$(bc GetDefaultTarget)" = 's "custom.target"'
sc start later@blue.service
test "$(state base@blue.service)" = active
test "$(prop masked@blue.service LoadState)" = masked
timeout 8 "$binary" --unit-path="$PWD" start alias.service
sc start live.service
test "$(prop alias.service Id)" = live.service
test "$(prop alias.service MainPID)" = "$(prop live.service MainPID)"
sc start steady.timer
await_state steady.service active
stamp=$(prop steady.timer LastTriggerUSecMonotonic)
sleep .4
test "$(prop steady.timer LastTriggerUSecMonotonic)" = "$stamp"
sc stop steady.timer
rm live.service
sc daemon-reload
test "$(prop live.service CanStop)" = yes
sc stop live.service
test "$(state live.service)" = inactive
fails start badready.service
fails start nopid.service
test "$(prop nopid.service Result)" = timeout
sc start latepid.service
test "$(prop latepid.service MainPID)" = "$(cat "$root/late")"
sc stop latepid.service
fails start pre.service
test -e "$root/pre"
fails start badcondition.service
sc start optional.service
test -e "$root/post"
sc start hooks.service
fails stop hooks.service
test ! -e "$root/wrong"
test "$(prop hooks.service ExecMainStatus)" = 0
sc start burst.service
fails start burst.service
sc reset-failed burst.service
sc start burst.service
sc start env.service empty.path
test -d "$root/new/dir"
sc start b.service middle.service leaf.service
old=$(prop leaf.service MainPID)
sc restart b.service
for _ in {1..100}; do
    pid=$(prop leaf.service MainPID)
    [[ $pid != 0 && $pid != "$old" ]] && break
    sleep .05
done
test "$pid" != "$old"
test "$pid" != 0
sc start --no-block retry.service
await_state retry.service failed
test "$(prop retry.service Result)" = start-limit-hit
test "$(prop retry.service NRestarts)" = 2
bc EnableUnitFiles asbb 1 "$root/outside.service" false false
test -L outside.service
sc start outside.service

# The socket must re-arm even when the service never entered activating.
unit gate.service '[Service]' Type=oneshot RemainAfterExit=yes "ExecStart=/bin/test -e $root/allow"
unit request.service '[Unit]' Requires=gate.service After=gate.service '[Service]' \
    "ExecStart=/bin/sh -c 'touch $root/accepted; exec sleep 60'"
unit request.socket '[Socket]' "ListenStream=$root/request"
sc start request.socket
connect() { python3 -c 'import socket, sys; socket.socket(socket.AF_UNIX).connect(sys.argv[1])' "$root/request"; }
connect
await_state gate.service failed
touch "$root/allow"
sc reset-failed gate.service
sc start gate.service
connect
await_state request.service active
# Type=simple becomes active at fork, before the shell executes touch.
for _ in {1..100}; do test -f "$root/accepted" && break; sleep .05; done
test -f "$root/accepted"
sc stop request.socket request.service

unit spec@.service '[Unit]' 'Description=Worker %i' '[Service]' Type=oneshot "EnvironmentFile=$root/%i.env" \
    'ExecStart=/bin/test "${FLAG}" = yes'
echo FLAG=yes >"$root/green.env"
sc start spec@green.service
test "$(prop spec@green.service Description)" = 'Worker green'
unit failedsetup.service '[Service]' Type=oneshot ExecStart=/missing "ExecStopPost=/usr/bin/touch $root/setup"
fails start failedsetup.service
test -e "$root/setup"
unit broken.service '[Service]' Type=oneshot "ExecStartPre=/usr/bin/touch $root/%Z" ExecStart=/bin/true
sc start broken.service
test ! -e "$root/%Z"
unit signaled.service '[Service]' Type=oneshot "ExecStart=/bin/sh -c 'kill -TERM \$\$'"
fails start signaled.service
unit never.service '[Service]' Type=oneshot "ExecCondition=/bin/sh -c 'exit 3'" ExecStart=/bin/false "ExecStopPost=/usr/bin/touch $root/skipped"
sc start never.service
test -e "$root/skipped"
test "$(prop never.service ExecMainStatus)" = 0
suffix=$(printf 'x%.0s' {1..500})
# Keep the instance within UNIT_NAME_MAX while expanding a long literal suffix.
instance=${suffix:0:120}
unit long@.service '[Service]' Type=oneshot "ExecStart=/bin/test %i$suffix = $instance$suffix"
sc start "long@$instance.service"
unit search.service '[Service]' Type=oneshot 'ExecSearchPath=/nonexistent:/usr/bin' ExecStart=true
sc start search.service

# Instance aliases installed by enable point at the template itself.
ln -s base@.service alt@red.service
sc start alt@red.service
test "$(prop alt@red.service Id)" = base@red.service
test "$(prop base@red.service MainPID)" -gt 1
unit repeat.service '[Service]' 'ExecStart=/bin/sleep 60' 'ExecStopPost=/bin/true'
sc start repeat.service
sc stop repeat.service
sc start repeat.service
sc stop repeat.service
unit quiet.service '[Service]' Type=oneshot ExecStart=/bin/false Restart=on-failure RestartSec=1min \
    "ExecStopPost=/bin/sh -c 'echo done >>$root/quiet'"
sc start --no-block quiet.service
for _ in {1..100}; do [[ $(prop quiet.service SubState) == auto-restart ]] && break; sleep .05; done
test "$(prop quiet.service SubState)" = auto-restart
sc stop quiet.service
test "$(wc -l <"$root/quiet")" = 1

unit clock.service '[Service]' Type=oneshot RemainAfterExit=yes \
    "ExecStart=:/bin/sh -c 'echo \$\$ >$root/clockpid'" ExecReload=/bin/true
sc start clock.service
test "$(prop clock.service MainPID)" = 0
test "$(prop clock.service ExecMainPID)" = "$(cat "$root/clockpid")"
busctl --address=unix:path=/run/systemd/private get-property org.freedesktop.systemd1 \
    /org/freedesktop/systemd1/unit/clock_2eservice org.freedesktop.systemd1.Service ExecStartEx | grep -q no-env-expand
entered=$(prop clock.service ActiveEnterTimestampMonotonic)
left=$(prop clock.service InactiveExitTimestampMonotonic)
(( left > 0 && left <= entered && entered < 1000000000000000 ))
test "$(prop clock.service ActiveExitTimestampMonotonic)" = 0
sc reload clock.service
test "$(prop clock.service ActiveEnterTimestampMonotonic)" = "$entered"
sc stop clock.service
exited=$(prop clock.service ActiveExitTimestampMonotonic)
inactive=$(prop clock.service InactiveEnterTimestampMonotonic)
(( entered < exited && exited <= inactive ))
test "$(prop clock.service StateChangeTimestampMonotonic)" = "$inactive"

unit deadline.service '[Service]' Type=notify TimeoutSec=300ms TimeoutStopSec=2s 'ExecStart=/bin/sleep 60'
fails start deadline.service
test "$(prop deadline.service Result)" = timeout
for setting in TimeoutStartUSec:300000 TimeoutStopUSec:2000000; do
    test "$(busctl --address=unix:path=/run/systemd/private get-property org.freedesktop.systemd1 \
        /org/freedesktop/systemd1/unit/deadline_2eservice org.freedesktop.systemd1.Service "${setting%:*}")" = "t ${setting#*:}"
done

# Query order and multiplicity are independent of the manager's unit list.
listed=$(bc ListUnitsByNames as 3 base@red.service clock.service base@red.service)
[[ $listed == 'a(ssssssouso) 3 "base@red.service"'*'"clock.service"'*'"base@red.service"'* ]]
"$binary" --unit-path="$PWD" show base@red.service -p ActiveState | grep -qx ActiveState=active
: >zero.service
ln -s zero.service indirect.service
test "$(prop indirect.service LoadState)" = masked

# Aliases used in Socket.Service must preserve descriptor passing.
unit real@.service '[Service]' Type=oneshot RemainAfterExit=yes 'ExecStart=/bin/test ${LISTEN_FDS} = 1'
ln -s real@.service proxy@green.service
unit portal@.socket '[Socket]' 'Service=proxy@%i.service' "ListenStream=$root/portal-%i"
sc start portal@green.socket
python3 -c 'import socket, sys; socket.socket(socket.AF_UNIX).connect(sys.argv[1])' "$root/portal-green"
await_state real@green.service active
test "$(prop portal@green.socket SubState)" = running

# A process ID that belongs to the manager must never be adopted.
echo "$mgr" >"$root/unsafe"
unit invalidpid.service '[Service]' Type=forking "PIDFile=$root/unsafe" TimeoutStartSec=250ms ExecStart=/bin/true
fails start invalidpid.service
test "$(prop invalidpid.service Result)" = timeout

# A startup timeout is abnormal but is not an unhandled signal.
for policy in on-abnormal on-abort; do
    unit "$policy.service" '[Unit]' StartLimitBurst=1 '[Service]' Type=notify TimeoutStartSec=200ms \
        "Restart=$policy" RestartSec=20ms 'ExecStart=/bin/sleep 60'
    sc start --no-block "$policy.service"
    await_state "$policy.service" failed
done
test "$(prop on-abnormal.service NRestarts)" = 1
test "$(prop on-abort.service NRestarts)" = 0
