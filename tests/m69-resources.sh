#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 60' >bad.service
printf '%s\n' '[Path]' PathChanged=/tmp/loop >bad.path
ln -s loop /tmp/loop
printf '%s\n' '[Service]' ExecCondition=/bin/false ExecStart=/bin/true ExecStopPost=/bin/false >skip.service
cat >helper <<'SH'
trap '' TERM
sleep 60 &
echo $! >/tmp/child
wait
SH
printf '%s\n' '[Service]' "ExecStartPre=/bin/sh $PWD/helper" 'ExecStart=/bin/sleep 60' >pre.service
printf '%s\n' '[Service]' "ExecReload=/bin/sh $PWD/helper" 'ExecStart=/bin/sleep 60' >live.service
boot
sc start skip
[[ $(sc show skip -p Result --value) == condition ]]
if sc start bad.path; then exit 1; fi
sc is-failed --quiet bad.path
rm /tmp/loop
sc start bad.path
ln -s loop /tmp/loop
sc daemon-reload
sc is-failed --quiet bad.path
sc start live
main=$(sc show live -p MainPID --value)
for name in pre live; do
    rm -f /tmp/child
    if [[ $name == pre ]]; then sc start --no-block pre; else sc reload --no-block live; fi
    for _ in {1..80}; do [[ -s /tmp/child ]] && break; sleep .05; done
    child=$(cat /tmp/child)
    control=$(sc show "$name" -p ControlPID --value)
    (( control > 1 && child > 1 ))
    kill -KILL "$mgr"
    wait "$mgr" || :
    # A conflicting control PID in another snapshot must never kill a known main process.
    dir=/run/systemd-lite
    ticks=$(sed -n 's/^main_starttime=//p' "$dir/live.service")
    sed -i "s/^control_pid=.*/control_pid=$main/;s/^control_starttime=.*/control_starttime=$ticks/" "$dir/skip.service"
    boot
    for pid in "$child" "$control"; do
        for _ in {1..60}; do
            [[ ! -e /proc/$pid/stat ]] || grep -q ') Z ' /proc/$pid/stat && break
            sleep .05
        done
        [[ ! -e /proc/$pid/stat ]] || grep -q ') Z ' /proc/$pid/stat
    done
    [[ $(sc show live -p MainPID --value) == "$main" ]]
    grep -qv ') Z ' "/proc/$main/stat"
done
sc stop live
idle
