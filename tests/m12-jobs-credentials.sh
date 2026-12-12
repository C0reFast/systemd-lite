#!/usr/bin/env bash
# Exercise job completion, required dependencies and local account lookup
# through real systemctl and busctl clients.
set -euo pipefail
source "$(dirname "$0")/require-test-container.sh"

binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    if [[ -n "${daemon_pid:-}" ]]; then
        kill -KILL "$daemon_pid" 2>/dev/null || true
        wait "$daemon_pid" 2>/dev/null || true
    fi
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
mkdir -p "$units" "$root/home"
printf 'sl-m12-known:x:%s:%s:Test Account:%s:/bin/sh\n' "$(id -u)" "$(id -g)" "$root/home" >>/etc/passwd
printf 'sl-m12:x:%s:%s::%s:/bin/sh\n' "$(id -u)" "$(id -g)" "$root/home" >>/etc/passwd
printf 'sl-m12-zero:x:01000:01000::%s:/bin/sh\n' "$root/home" >>/etc/passwd
printf 'sl-m12-zero-group:x:01001:\n' >>/etc/group
chmod 0755 "$root"
chown 1000:1000 "$root/home"

printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'test ! -e $root/fail-start'" 'ExecReload=/bin/true' \
    >"$units/demo.service"
printf '%s\n' '[Service]' 'Type=oneshot' \
    "ExecStart=/bin/sh -c 'test -e $root/allow-dependency'" >"$units/failing.service"
for dependency in missing failing; do
    printf '%s\n' '[Unit]' "Requires=$dependency.service" "After=$dependency.service" \
        '[Service]' 'Type=oneshot' "ExecStart=/bin/touch $root/$dependency.ran" \
        >"$units/needs-$dependency.service"
done
printf '%s\n' '[Service]' 'Type=notify' 'NotifyAccess=all' \
    "ExecStart=/bin/sh -c 'if test -e $root/restarting; then touch $root/restart-start; while test ! -e $root/resume-start; do sleep 0.05; done; fi; systemd-notify --ready; exec sleep 300'" \
    "ExecStop=/bin/sh -c 'touch $root/restart-stop; while test ! -e $root/resume-stop; do sleep 0.05; done'" \
    >"$units/notify.service"
printf '%s\n' '[Service]' 'Type=oneshot' 'User=sl-m12-zero' 'WorkingDirectory=~' \
    "ExecStart=/bin/sh -c 'id -u >$root/home/uid; id -g >$root/home/gid'" \
    >"$units/zero-id.service"
printf '%s\n' '[Service]' 'Type=oneshot' 'User=sl-m12-zero' 'Group=sl-m12-zero-group' \
    "ExecStart=/bin/sh -c 'id -g >$root/home/named-gid'" \
    >"$units/zero-group.service"
printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'echo start >>$root/start-runs; if test -e $root/stopping; then touch $root/second-start; while test ! -e $root/finish-start; do sleep 0.05; done; fi'" \
    "ExecStop=/bin/sh -c 'touch $root/stopping; while test ! -e $root/finish-stop; do sleep 0.05; done'" \
    >"$units/start-during-stop.service"
for account in sl-m12-known sl-m12; do
    printf '%s\n' '[Service]' 'Type=oneshot' "User=$account" 'WorkingDirectory=~' \
        "ExecStart=/bin/sh -c 'pwd >$root/$account.pwd'" >"$units/$account.service"
done

printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    "ExecStart=/bin/sh -c 'touch $root/entered; while test ! -e $root/release; do sleep 0.05; done'" >"$units/gate.service"
printf '%s\n' '[Unit]' 'Requires=gate.service' 'After=gate.service' '[Service]' \
    'Type=oneshot' "ExecStart=/bin/touch $root/unexpected" >"$units/queued.service"
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 300' >"$units/restart-only.service"
cat >"$units/reloadable.service" <<EOF
[Service]
ExecStart=/bin/sleep 300
ExecReload=/bin/touch $root/reloaded
EOF
cat >"$root/check-env.py" <<'EOF'
entries = open("/proc/self/environ", "rb").read().split(b"\0")
assert [v for v in entries if v.startswith(b"SL_PRIORITY=")] == [b"SL_PRIORITY=unit"]
EOF
printf '%s\n' '[Service]' 'Type=oneshot' 'Environment=SL_PRIORITY=unit' \
    "ExecStart=/usr/bin/python3 $root/check-env.py" >"$units/env.service"
export SL_PRIORITY=inherited

# Poison freed blocks so the lookup with a populated GECOS detects a dangling home.
GLIBC_TUNABLES=glibc.malloc.tcache_count=0 MALLOC_PERTURB_=165 \
    "$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
test -S /run/systemd/private

sc() { timeout 10 systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address=unix:path=/run/systemd/private "$@"; }
fails=0
expect_failure() {
    local status=0
    sc "$@" || status=$?
    if [[ "$status" = 0 || "$status" = 124 ]]; then
        echo "Expected $* to fail promptly, got exit $status" >&2
        fails=1
    fi
}

sc set-environment SL_PRIORITY=manager
sc start env.service
sc start reloadable.service
pid=$(sc show -p MainPID --value reloadable.service)
sc reload-or-restart reloadable.service
test -e "$root/reloaded"
test "$(sc show -p MainPID --value reloadable.service)" = "$pid"
rm "$root/reloaded"
unit_path=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager GetUnit s reloadable.service | cut -d'"' -f2)
bc call org.freedesktop.systemd1 "$unit_path" org.freedesktop.systemd1.Unit ReloadOrTryRestart s replace
for _ in $(seq 1 100); do [[ -e "$root/reloaded" ]] && break; sleep 0.05; done
test -e "$root/reloaded"
test "$(sc show -p MainPID --value reloadable.service)" = "$pid"
sc stop reloadable.service
sc try-reload-or-restart reloadable.service
test "$(sc show -p MainPID --value reloadable.service)" = 0
sc reload-or-restart reloadable.service
sc is-active --quiet reloadable.service
sc stop reloadable.service
sc start restart-only.service
pid=$(sc show -p MainPID --value restart-only.service)
sc reload-or-restart restart-only.service
new_pid=$(sc show -p MainPID --value restart-only.service)
[[ "$new_pid" != 0 && "$new_pid" != "$pid" ]]
sc stop restart-only.service
expect_failure start failing.service
sc --no-block start gate.service
for _ in $(seq 1 100); do [[ -f "$root/entered" ]] && break; sleep 0.05; done
test -f "$root/entered"
sc --no-block start queued.service
bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ClearJobs
jobs=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ListJobs)
[[ "$jobs" == *gate.service* && "$jobs" != *queued.service* ]]
touch "$root/release"
sc start gate.service
test ! -e "$root/unexpected"
sc is-failed --quiet failing.service

expect_failure reload demo.service
sc start demo.service
touch "$root/fail-start"
expect_failure restart demo.service
unlink "$root/fail-start"
sc start demo.service
sc restart demo.service

wait_file() {
    for _ in $(seq 1 100); do [[ -e "$1" ]] && return 0; sleep 0.05; done
    echo "Timed out waiting for $1" >&2
    return 1
}
sc start notify.service
touch "$root/restarting"
reply=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager RestartUnit ss notify.service replace)
[[ "$reply" =~ ^o\ \"(/org/freedesktop/systemd1/job/[0-9]+)\"$ ]]
job_path=${BASH_REMATCH[1]}
for phase in stop start; do
    wait_file "$root/restart-$phase"
    type=$(bc get-property org.freedesktop.systemd1 "$job_path" org.freedesktop.systemd1.Job JobType)
    if [[ "$type" != 's "restart"' ]]; then
        echo "Expected $job_path JobType=restart in $phase phase, got $type" >&2
        fails=1
    fi
    touch "$root/resume-$phase"
done
for _ in $(seq 1 100); do sc is-active --quiet notify.service && break; sleep 0.05; done
sc is-active --quiet notify.service
sc stop notify.service

sc start start-during-stop.service
sc --no-block stop start-during-stop.service
wait_file "$root/stopping"
reply=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
    org.freedesktop.systemd1.Manager StartUnit ss start-during-stop.service replace)
[[ "$reply" =~ ^o\ \"(/org/freedesktop/systemd1/job/[0-9]+)\"$ ]]
job_path=${BASH_REMATCH[1]}
test "$(bc get-property org.freedesktop.systemd1 "$job_path" org.freedesktop.systemd1.Job JobType)" = 's "start"'
touch "$root/finish-stop"
wait_file "$root/second-start"
test "$(bc get-property org.freedesktop.systemd1 "$job_path" org.freedesktop.systemd1.Job JobType)" = 's "start"'
touch "$root/finish-start"
for _ in $(seq 1 100); do
    if ! bc get-property org.freedesktop.systemd1 "$job_path" org.freedesktop.systemd1.Job JobType >/dev/null 2>&1; then
        break
    fi
    sleep 0.05
done
runs=$(wc -l <"$root/start-runs")
state=$(sc show start-during-stop.service -p ActiveState --value)
if [[ "$runs" != 2 || "$state" != active ]]; then
    echo "Expected StartUnit during stop to restart the service, got state=$state and ExecStart runs=$runs" >&2
    fails=1
fi

for dependency in missing failing; do
    expect_failure start "needs-$dependency.service"
    if [[ -e "$root/$dependency.ran" ]]; then
        echo "Started with unavailable required dependency $dependency" >&2
        fails=1
    fi
done
touch "$root/allow-dependency"
sc start needs-failing.service
test -e "$root/failing.ran"
for account in sl-m12-known sl-m12; do
    sc start "$account.service" || fails=1
    if [[ ! -f "$root/$account.pwd" || "$(cat "$root/$account.pwd")" != "$root/home" ]]; then
        echo "Expected WorkingDirectory=~ to use the home of $account" >&2
        fails=1
    fi
done
if ! sc start zero-id.service || [[ $(cat "$root/home/uid") != 1000 || $(cat "$root/home/gid") != 1000 ]]; then
    echo "Expected leading-zero passwd UID and GID to resolve to decimal 1000" >&2
    fails=1
fi
if ! sc start zero-group.service || [[ $(cat "$root/home/named-gid") != 1001 ]]; then
    echo "Expected leading-zero group GID to resolve to decimal 1001" >&2
    fails=1
fi
printf '%s\n' '[Service]' Type=oneshot User=1000 Group=1001 'WorkingDirectory=~' \
    "ExecStart=/bin/sh -c 'id -u >$root/home/actual-uid; id -g >$root/home/actual-gid'" \
    'ExecStart=/bin/test %U = 1000' 'ExecStart=/bin/test %G = 1001' >"$units/numeric.service"
sc start numeric.service
test "$(cat "$root/home/actual-uid")" = 1000
test "$(cat "$root/home/actual-gid")" = 1001
jobs=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ListJobs)
if [[ "$jobs" != 'a(usssoo) 0' ]]; then
    echo "Expected an empty job list, got $jobs" >&2
    fails=1
fi
exit "$fails"
