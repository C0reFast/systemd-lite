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
prop() { sc show "$1" -p "$2" --value; }
fails() {
    local rc=0
    "$@" && return 1 || rc=$?
    (( rc != 124 ))
}
unit task@.service '[Service]' 'ExecStart=/bin/sleep 60' '[Install]' DefaultInstance=blue WantedBy=test.target
ln -s task@.service alias@.service
unit single.service '[Service]' 'ExecStart=/bin/sleep 60' '[Install]' Alias=other.service
unit conflict.service '[Unit]' Conflicts=other.service Before=other.service '[Service]' 'ExecStart=/bin/sleep 60'
unit member.service '[Unit]' PartOf=other.service After=single.service '[Service]' 'ExecStart=/bin/sleep 60' 'ExecStop=/bin/sleep .25'
unit dup.service '[Service]' ExecStart=/bin/true ExecStart=/bin/false
unit identity.service '[Service]' 'Environment=ID=%U' User=nobody ExecStart=/bin/true
unit bad.service '[Service]' Type=dbus BusName=org.example.Absent ExecStart=/bin/true
unit socket.service '[Service]' Sockets=socket.socket Sockets= 'ExecStart=/bin/sleep 60'
unit socket.socket '[Socket]' ListenStream=/tmp/listen RemoveOnStop=yes ExecStartPre=/bin/touch\ /tmp/pre ExecStartPost=/bin/touch\ /tmp/post
unit badlink.service '[Service]' ExecStart=/bin/true '[Install]' WantedBy=test.target Also=missing.service
unit late.service '[Unit]' 'ConditionPathExists=/tmp/gate' '[Service]' 'ExecStart=/bin/sleep 60'
unit late.path '[Path]' 'PathChanged=/tmp/edge' DirectoryMode=0700
touch /tmp/edge
unit timeout.service '[Service]' Type=notify 'ExecStart=/bin/sleep 60' TimeoutStartSec=200ms SendSIGKILL=no
unit quiet.service '[Service]' Type=oneshot ExecStart=/bin/false Restart=on-failure RestartSec=1min
unit group.service '[Service]' "ExecStart=:/bin/sh -c 'sleep 55 & echo \$! >/tmp/child; sleep .2'"
unit run.service '[Service]' 'ExecStart=/bin/sleep 60'
unit run.timer '[Timer]' OnActiveSec=120ms AccuracySec=1ms
unit one.service '[Service]' Type=oneshot ExecStart=/bin/true ExecStart=/bin/false ExecStart=/bin/touch\ /tmp/never
unit slow.service '[Service]' Type=notify TimeoutStartSec=2s 'ExecStart=/bin/sleep 60'
unit lost.service '[Service]' 'ExecStart=/bin/sleep 60'
boot
trap cleanup EXIT
sc start task@x alias@x
test "$(prop task@x MainPID)" = "$(prop alias@x MainPID)"
bc EnableUnitFiles asbb 1 task@.service false false
test -L test.target.wants/task@blue.service
fails bc EnableUnitFiles asbb 1 badlink.service false false
test ! -L test.target.wants/badlink.service
sc show other.service -p LoadState
bc EnableUnitFiles asbb 1 single.service false false
test "$(sc is-enabled single.service)" = enabled
sc start single other member
test "$(prop single MainPID)" = "$(prop other MainPID)"
test "$(prop single ConsistsOf)" = member.service
sc start conflict
test "$(state single)" = inactive
test "$(state member)" = inactive
test "$(prop identity Environment)" = "ID=$(id -u nobody)"
test "$(prop dup LoadState)" = bad-setting
fails sc start bad
sc start socket
test "$(state socket.socket)" = inactive
sc stop socket
sc start socket.socket
test -f /tmp/pre
test -f /tmp/post
mv /tmp/listen /tmp/original
touch /tmp/listen
sc stop socket.socket
test -f /tmp/listen
sc start late.path
test "$(prop late.path DirectoryMode)" = 0700
echo x >>/tmp/edge
sleep .25
test "$(prop late.path SubState)" = waiting
touch /tmp/gate
echo y >>/tmp/edge
await_state late active
sc start --no-block timeout
await_state timeout activating
pid=$(prop timeout MainPID)
await_state timeout failed
test "$pid" -gt 1
! kill -0 "$pid" 2>/dev/null || exit 1
fails sc start quiet
test "$(prop quiet SubState)" = auto-restart
test -z "$(prop quiet Job)"
sc stop quiet
sc start group
await_state group inactive
[[ ! -e /proc/$(cat /tmp/child)/status ]] || grep -q '^State:.*Z' "/proc/$(cat /tmp/child)/status"
sc start run
sc start run.timer
sleep .3
sc stop run
sleep .2
test "$(state run)" = inactive
fails sc start one
sc show one -p ExecStart |grep 'path=/bin/touch'|grep 'pid=0'
"$binary" --unit-path="$PWD" show one.service -p ExecMainPID |grep -Fx "ExecMainPID=$(prop one ExecMainPID)"
echo '# edited' >>one.service
test "$(prop one NeedDaemonReload)" = yes
bc StartTransientUnit 'ssa(sv)a(sa(sv))' -- env.service replace 2 EnvironmentFiles 'a(sb)' 1 /tmp/notfound true ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false 0
sc start lost
rm lost.service
sc daemon-reload
fails bc StartTransientUnit 'ssa(sv)a(sa(sv))' -- lost.service replace 1 ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false 0
# Do not cancel a running job or allow a dependent past a canceled requirement.
unit gate.service '[Service]' Type=oneshot 'ExecStart=/bin/sleep 1'
unit dep.service '[Unit]' Requires=gate.service After=gate.service '[Service]' 'ExecStart=/bin/sleep 60'
unit app.service '[Unit]' Requires=dep.service After=dep.service '[Service]' 'ExecStart=/bin/touch /tmp/unexpected'
sc start --no-block app
await_state gate activating
jobs=$(bc ListJobs)
[[ $jobs == *'"app.service" "start" "waiting"'* && $jobs == *'"gate.service" "start" "running"'* ]]
gate=$(prop gate Job)
bc CancelJob u "$gate"
test "$(prop gate Job)" = "$gate"
bc CancelJob u "$(prop dep Job)"
await_state gate inactive
test ! -e /tmp/unexpected
test -z "$(prop app Job)"

unit once.service '[Service]' Type=oneshot Restart=always ExecStart=/bin/true
test "$(prop once LoadState)" = bad-setting
unit again.service '[Unit]' Requires=quiet.service After=quiet.service '[Service]' 'ExecStart=/bin/touch /tmp/unexpected'
fails sc start again
test -z "$(prop again Job)"
test ! -e /tmp/unexpected
sc stop quiet
unit daemon.service '[Service]' Type=forking "ExecStart=/bin/sh -c 'sleep 45 & echo \$! >/tmp/daemon'"
sc start daemon
test "$(prop daemon MainPID)" = "$(cat /tmp/daemon)"
bc KillUnit ssi daemon.service main 19
sleep .1
grep -q '^State:.*T' "/proc/$(cat /tmp/daemon)/status"
bc KillUnit ssi daemon.service main 18
sc stop daemon
unit hook.service '[Service]' 'ExecStartPre=/bin/false' 'ExecStart=/bin/true'
fails sc start hook
sc show hook -p ExecStartPre |grep 'status=1'
unit delayed.service '[Service]' 'ExecStart=/bin/sleep 60' 'ExecReload=/bin/sleep .8' 'ExecStop=/bin/sleep .8'
sc start delayed
sc reload --no-block delayed
await_state delayed reloading
old=$(prop delayed Job)
sc reload --no-block delayed
test "$(prop delayed Job)" = "$old"
await_state delayed active
sc stop --no-block delayed
await_state delayed deactivating
old=$(prop delayed Job)
sc try-restart delayed
test "$(prop delayed Job)" = "$old"
await_state delayed inactive
unit transient.socket '[Socket]' ListenStream=/tmp/request
unit transient.service '[Unit]' ConditionPathExists=/tmp/allow '[Service]' Sockets=transient.socket 'ExecStart=/bin/sleep 60'
sc start transient.socket
python3 -c 'import socket; socket.socket(socket.AF_UNIX).connect("/tmp/request")'
sleep .25
touch /tmp/allow
await_state transient active
# Changing a listener's destination must reactivate polling on the old fd.
unit swap.socket '[Socket]' ListenStream=/tmp/swap Service=first.service
unit first.service '[Service]' Sockets=swap.socket 'ExecStart=/bin/sleep 60'
unit second.service '[Service]' Sockets=swap.socket 'ExecStart=/bin/sleep 60'
sc start first
sed -i 's/first/second/' swap.socket
sc daemon-reload
sc stop first
python3 -c 'import socket; socket.socket(socket.AF_UNIX).connect("/tmp/swap")'
await_state second active
sc stop swap.socket second

# Respect force=false and expose nested absolute unit files by name.
mkdir -p clash.target.wants nested
unit clash.service '[Service]' ExecStart=/bin/true '[Install]' WantedBy=clash.target
ln -s ../one.service clash.target.wants/clash.service
fails bc EnableUnitFiles asbb 1 clash.service false false
test "$(readlink clash.target.wants/clash.service)" = ../one.service
# A later failure must restore the exact relative target replaced by force.
fails bc EnableUnitFiles asbb 2 clash.service missing-install.service false true
test "$(readlink clash.target.wants/clash.service)" = ../one.service
unit nested/local.service '[Service]' ExecStart=/bin/true '[Install]' WantedBy=test.target
bc EnableUnitFiles asbb 1 "$PWD/nested/local.service" false false
test "$(prop local LoadState)" = loaded
unit standalone@x.service '[Service]' ExecStart=/bin/true
"$binary" --unit-path="$PWD" --unit-path="$PWD" list-unit-files >"$root/files"
test "$(grep -c '^standalone@x.service ' "$root/files")" = 1

# Check the reverse Before edge via an alias as well as a cycle added mid-job.
unit prior.service '[Unit]' Before=alternate.service '[Service]' Type=oneshot 'ExecStart=/bin/sleep .3' ExecStart=/bin/false
unit later.service '[Unit]' Requires=prior.service '[Service]' 'ExecStart=/bin/touch /tmp/early'
ln -s later.service alternate.service
fails sc start later
test ! -e /tmp/early
unit left.service '[Unit]' Requires=gate.service After=gate.service '[Service]' 'ExecStart=/bin/sleep 60'
unit right.service '[Unit]' Requires=gate.service 'After=gate.service left.service' '[Service]' 'ExecStart=/bin/sleep 60'
sc start --no-block left right
await_state gate activating
sed -i 's/^After=.*/After=gate.service right.service/' left.service
sc daemon-reload
await_state gate inactive
test -z "$(prop right Job)"
test -z "$(prop left Job)"
test "$(state left)" = inactive

# Check that a stop in progress cannot lose a new implicit start request.
unit needed.service '[Service]' 'ExecStart=/bin/sleep 60' 'ExecStop=/bin/sleep .4'
unit client.service '[Unit]' Requires=needed.service After=needed.service '[Service]' 'ExecStart=/bin/sleep 60'
sc start needed
sc stop --no-block needed
await_state needed deactivating
sc start client
test "$(state needed)" = active
unit child.service '[Unit]' Requires=needed.service After=needed.service '[Service]' Restart=on-failure RestartSec=1s \
    "ExecStart=/bin/sh -c 'if test -e /tmp/retried; then exec sleep 60; fi; touch /tmp/retried; exit 5'"
sc start child
for _ in {1..100}; do [[ $(prop child SubState) == auto-restart ]] && break; sleep .02; done
# Suppress stop propagation so the retry must start its missing prerequisite.
test "$(prop child SubState)" = auto-restart
sc stop --job-mode=ignore-requirements needed
await_state needed inactive
await_state child active
test "$(state needed)" = active
sc reset-failed child
"$binary" --unit-path="$PWD" show child.service -p NRestarts |grep -Fx NRestarts=0

unit status.service '[Service]' Type=notify NotifyAccess=all 'ExecStartPost=/bin/test -n ${NOTIFY_SOCKET}' \
    "ExecStart=/bin/sh -c 'if test -f /tmp/seen; then systemd-notify --ready; else touch /tmp/seen; systemd-notify --ready --status=old; fi; exec sleep 60'"
sc start status
test "$(prop status StatusText)" = old
sc restart status
test -z "$(prop status StatusText)"
unit edge.target '[Unit]' Description=Edge
unit edge.path '[Path]' PathChanged=/tmp/again Unit=edge.target
touch /tmp/again
sc start edge.path
for _ in 1 2; do
    echo x >>/tmp/again
    await_state edge.target active
    sc stop edge.target
done
unit missing.timer '[Timer]' OnActiveSec=80ms AccuracySec=1ms
sc start missing.timer
await_state missing.timer failed
test -z "$(prop missing.timer LastTriggerUSec)"
unit watch.timer '[Timer]' OnUnitActiveSec=120ms AccuracySec=1ms
unit watch.service '[Service]' 'ExecStart=/bin/sleep 60'
sc start watch.timer
sc start watch
sleep .3
test "$(prop watch.timer SubState)" = running
unit stuck.service '[Service]' TimeoutStopSec=100ms FinalKillSignal=SIGUSR1 \
    "ExecStart=/bin/sh -c 'trap \"\" TERM USR1; touch /tmp/up; exec sleep 50'"
sc start stuck
for _ in {1..100}; do [[ -f /tmp/up ]] && break; sleep .02; done
test -f /tmp/up
fails sc stop stuck
test "$(prop stuck Result)" = timeout
test "$(state stuck)" = failed
unit pre.service '[Service]' KillMode=none 'ExecStartPre=/bin/sleep 60' ExecStart=/bin/true
sc start --no-block pre
await_state pre activating
sc stop pre
test "$(state pre)" = inactive
unit cleanup.service '[Service]' 'ExecStart=/bin/sleep 60' "ExecStopPost=/bin/sh -c 'echo x >>/tmp/cleanup; sleep 1'"
sc start cleanup
sc stop --no-block cleanup
for _ in {1..100}; do [[ -f /tmp/cleanup ]] && break; sleep .02; done
test -f /tmp/cleanup
sc start --no-block slow
await_state slow activating
kill -KILL "$mgr"; wait "$mgr" || :
boot
test "$(state slow)" != active
sc stop lost
await_state slow failed
await_state cleanup inactive
test "$(wc -l </tmp/cleanup)" = 1
echo 'm14-review OK'
