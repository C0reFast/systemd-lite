#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR

cat >notify.py <<'PY'
import os, signal, socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.connect(os.environ['NOTIFY_SOCKET'])
signal.signal(signal.SIGHUP, lambda *_: os._exit(0))
s.send(b'READY=1')
time.sleep(60)
PY
printf '%s\n' '[Service]' Type=notify-reload "ExecStart=/usr/bin/python3 $PWD/notify.py" >notify.service
for hook in ExecStartPost ExecStop ExecStopPost ExecCondition; do
    printf '%s\n' '[Service]' 'ExecStart=/bin/sleep 60' \
        "$hook=/bin/sh -c 'sleep 60 & echo \$! >/tmp/$hook'" >"$hook.service"
done
for mode in yes no custom; do
    cat >"$mode.service" <<UNIT
[Service]
ExecStart=/bin/sleep 60
ExecReload=/bin/sh -c 'trap "" TERM; touch /tmp/reloading-$mode; exec sleep 60'
TimeoutStopSec=400ms
SendSIGKILL=${mode/custom/yes}
ExecStop=/bin/true
ExecStop=/bin/sh -c 'kill -0 \$MAINPID && echo \$MAINPID >/tmp/stopped-$mode'
UNIT
    if [[ $mode == custom ]]; then echo FinalKillSignal=SIGTERM >>"$mode.service"; fi
done
cat >retry.service <<'UNIT'
[Service]
Type=notify
TimeoutStartSec=500ms
TimeoutStopSec=2s
Restart=on-failure
RestartSec=100ms
ExecStart=/bin/sh -c 'trap "" TERM; exec sleep 60'
UNIT
printf '%s\n' '[Service]' Restart=always 'ExecStart=/bin/sleep 60' 'ExecStop=/bin/sleep 1' >manual.service

gone() {
    for _ in {1..50}; do
        [[ ! -e /proc/$1/stat ]] || grep -q ') Z ' "/proc/$1/stat" && return 0
        sleep .05
    done
    return 1
}
boot
# Both a direct child and a process adopted after a manager restart must fail reload.
for adopted in no yes; do
    sc start notify
    if [[ $adopted == yes ]]; then
        kill -KILL "$mgr"
        wait "$mgr" || :
        boot
    fi
    if sc reload notify; then exit 1; fi
    [[ $(sc show notify -p ReloadResult --value) == protocol ]]
    for _ in {1..40}; do [[ $(sc show notify -p ActiveState --value) == inactive ]] && break; sleep .05; done
    [[ $(sc show notify -p ActiveState --value) == inactive ]]
done
for hook in ExecStartPost ExecStop ExecStopPost ExecCondition; do
    sc start "$hook"
    sc stop "$hook"
    gone "$(cat "/tmp/$hook")"
done
for mode in yes no custom; do
    sc start "$mode"
    main=$(sc show "$mode" -p MainPID --value)
    sc reload --no-block "$mode"
    for _ in {1..80}; do [[ -e /tmp/reloading-$mode ]] && break; sleep .05; done
    control=$(sc show "$mode" -p ControlPID --value)
    (( main > 1 && control > 1 ))
    if sc stop "$mode"; then exit 1; fi
    [[ $(sc show "$mode" -p Result --value) == timeout ]]
    [[ $(cat "/tmp/stopped-$mode") == "$main" ]]
    gone "$main"
    if [[ $mode == yes ]]; then
        gone "$control"
    else
        kill -KILL "$control"
    fi
done
sc start manual
sc start --no-block retry
for _ in {1..80}; do
    [[ $(sc show retry -p SubState --value) == stop-sigterm ]] && break
    sleep .05
done
[[ $(sc show retry -p SubState --value) == stop-sigterm ]]
sc stop --no-block manual
for _ in {1..40}; do [[ $(sc show manual -p ControlPID --value) != 0 ]] && break; sleep .05; done
[[ $(sc show manual -p ControlPID --value) != 0 ]]
kill -KILL "$mgr"
wait "$mgr" || :
boot
for _ in {1..100}; do
    [[ $(sc show retry -p NRestarts --value) != 0 ]] && break
    sleep .05
done
[[ $(sc show retry -p NRestarts --value) != 0 ]]
[[ $(sc show manual -p ActiveState --value) == inactive ]]
[[ $(sc show manual -p NRestarts --value) == 0 ]]
sc stop retry || :
idle
