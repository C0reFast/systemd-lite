#!/usr/bin/env bash
set -Eeuo pipefail
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
source "$(dirname "$0")/load-test.bash"
unit() { local name=$1; shift; printf '%s\n' "$@" >"$name.service"; }
prop() { sc show "$1.service" -p "$2" --value; }
await() {
    for _ in {1..100}; do
        [[ $(prop "$1" "$2") == "$3" ]] && return 0
        sleep .05
    done
    return 1
}
unit base '[Service]' 'ExecStart=/bin/sleep 120'
unit hold '[Unit]' Requires=missing.service '[Service]' 'ExecStart=/bin/sleep 120' \
    'ExecStop=/bin/sh -c "while ! test -e /tmp/release; do sleep .05; done"'
unit retry '[Unit]' Requires=base.service After=base.service '[Service]' Restart=always RestartSec=30s ExecStart=/bin/false
unit binding '[Unit]' BindsTo=base.service After=base.service '[Service]' Type=notify 'ExecStart=/bin/sleep 120'
unit owner '[Service]' 'ExecStart=/bin/sleep 120'
unit member '[Unit]' PartOf=owner.service '[Service]' 'ExecStart=/bin/sleep 120'
boot

# A replacement that cannot load its dependencies must keep the running stop job.
sc start --job-mode=ignore-requirements hold
stop=$(bc StopUnit ss hold.service replace)
await hold ActiveState deactivating
if bc StartUnit ss hold.service replace; then exit 1; fi
[[ $(bc StopUnit ss hold.service replace) == "$stop" ]]
touch /tmp/release
idle
await hold ActiveState inactive

# Validate the start half before stopping a healthy service or its PartOf member.
sc start owner member
owner=$(prop owner MainPID)
member=$(prop member MainPID)
sed -i '1i[Unit]\nRequires=missing.service' member.service
sc daemon-reload
if sc restart owner; then exit 1; fi
idle
[[ $(prop owner MainPID) == "$owner" && $(prop member MainPID) == "$member" ]]
if sc restart member; then exit 1; fi
[[ $(prop member MainPID) == "$member" ]]

# An explicit stop of a prerequisite also cancels an outstanding restart timer.
sc start --no-block retry
await retry SubState auto-restart
sc stop base
await retry ActiveState inactive
idle

# A bound service awaiting READY must not outlive the service it follows.
sc start --no-block binding
await binding ActiveState activating
kill -KILL "$(prop base MainPID)"
await binding ActiveState inactive
idle

# A dependency stop must cancel activation even while ordering blocks dispatch.
unit gate '[Service]' Type=notify 'ExecStart=/bin/sleep 120'
unit waiting '[Unit]' Requires=base.service 'After=base.service gate.service' '[Service]' 'ExecStart=/bin/sleep 120'
sc start base
sc start --no-block gate
await gate ActiveState activating
bc StartUnit ss waiting.service replace
[[ $(bc ListJobs) == *waiting.service* ]]
sc stop base
sc stop gate
idle
await waiting ActiveState inactive

# Individually valid restart members must also be compatible with each other.
unit sibling '[Unit]' PartOf=owner.service '[Service]' 'ExecStart=/bin/sleep 120'
sc start sibling
sibling=$(prop sibling MainPID)
sed -i 's/^Requires=missing.service/Conflicts=sibling.service/' member.service
sc daemon-reload
if sc restart owner; then exit 1; fi
idle
[[ $(prop owner MainPID) == "$owner" && $(prop member MainPID) == "$member" ]]
[[ $(prop sibling MainPID) == "$sibling" ]]

# The active member will become inactive during restart and must participate
# in the start ordering graph, including edges to newly introduced units.
unit late '[Unit]' After=member.service '[Service]' 'ExecStart=/bin/sleep 120'
sed -i 's/^Conflicts=sibling.service/Requires=late.service\nAfter=late.service/' member.service
sc daemon-reload
if sc restart owner; then exit 1; fi
idle
[[ $(prop owner MainPID) == "$owner" && $(prop member MainPID) == "$member" ]]
[[ $(prop sibling MainPID) == "$sibling" ]]
echo 'm21-transactions OK'
