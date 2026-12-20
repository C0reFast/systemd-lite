#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
trap 'echo "failure at $LINENO: $BASH_COMMAND" >&2' ERR
for kind in simple exec oneshot; do
    printf '%s\n' '[Service]' "Type=$kind" RemainAfterExit=yes \
        "ExecStart=/bin/sh -c 'echo hit >>/tmp/$kind'" >"$kind.service"
done
boot
sc start simple exec oneshot
for kind in simple exec oneshot; do
    for _ in {1..80}; do
        [[ $(sc show "$kind" -p SubState --value) == exited ]] && break
        sleep .05
    done
    [[ $(sc show "$kind" -p SubState --value) == exited ]]
done
kill -KILL "$mgr"
wait "$mgr" || :
boot
for kind in simple exec oneshot; do
    [[ $(sc show "$kind" -p SubState --value) == exited ]]
    sc start "$kind"
    [[ $(wc -l <"/tmp/$kind") == 1 ]]
    sc stop "$kind"
done
idle
