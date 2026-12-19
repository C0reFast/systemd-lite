#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR

printf '%s\n' '[Service]' Type=notify 'ExecStart=/bin/sleep 90' >gate.service
printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 90' >live.service
ln -s live.service alias.service
boot
sc start live
[[ $(bc GetUnit s alias.service) == "$(bc GetUnit s live.service)" ]]
for _ in {1..4}; do
    reply=$(bc StartUnit ss gate.service replace)
    id=${reply##*/}
    id=${id%\"}
    [[ $(bc GetJob u "$id") == "$reply" ]]
    sc stop gate
    if bc GetJob u "$id"; then exit 1; fi
    bc StartTransientUnit 'ssa(sv)a(sa(sv))' gc.service replace 3 \
        Type s oneshot CollectMode s inactive-or-failed ExecStart 'a(sasb)' 1 /bin/true 1 /bin/true false 0
    idle
done
pid=$(sc show live -p MainPID --value)
kill -KILL "$mgr"
wait "$mgr" || :
boot
[[ $(sc show alias -p MainPID --value) == "$pid" ]]
# On kernels where pidfd_open is available the manager should watch the adopted process.
if python3 -c 'import os; os.close(os.pidfd_open(os.getpid()))' 2>/dev/null; then
    for _ in {1..80}; do
        grep -Eq "^Pid:[[:space:]]+$pid$" /proc/"$mgr"/fdinfo/* 2>/dev/null && break
        sleep .05
    done
    grep -Eq "^Pid:[[:space:]]+$pid$" /proc/"$mgr"/fdinfo/*
fi
kill -TERM "$pid"
for _ in {1..100}; do
    [[ $(sc show live -p MainPID --value) == 0 ]] && break
    sleep .05
done
[[ $(sc show live -p MainPID --value) == 0 ]]
sc start alias
[[ $(sc show live -p MainPID --value) -gt 1 ]]
sc stop live
idle
