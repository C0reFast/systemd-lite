#!/usr/bin/env bash
# M1 black-box: specifier and environment expansion parity with systemd.exec(5).
# Environment= expands % specifiers at load time ("Specifier expansion is
# performed"); $VAR inside assignments stays literal ("Variable expansion is
# not performed inside the strings"). $VAR expansion happens only on Exec*
# command lines. WorkingDirectory= and Exec* resolve specifiers too.
set -euo pipefail

if [[ "${SL_IN_NS:-}" != 1 && "${SL_NO_NS:-}" != 1 ]]; then
    exec unshare --user --map-root-user --pid --fork --mount-proc \
        env SL_IN_NS=1 bash "$0" "$@"
fi
[[ "${SL_NO_NS:-}" = 1 ]] || mount -t tmpfs tmpfs /run
binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    [[ -n "${daemon_pid:-}" ]] && kill "$daemon_pid" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
# %p is the escaped prefix; keep the root path escape-free so the expanded
# WorkingDirectory matches this literal directory name.
mkdir -p "$units" "$root/wd-wdspec"
sc() { systemctl --no-pager --no-ask-password "$@"; }
bc() { busctl --address="unix:path=/run/systemd/private" "$@"; }
wait_for() { local i; for i in $(seq 1 "$1"); do [[ -e "$2" ]] && return 0; sleep 0.1; done; echo "timed out: $2" >&2; return 1; }
wait_state() { local i; for i in $(seq 1 100); do sc show "$1" -p ActiveState | grep -q "ActiveState=$2" && return 0; sleep 0.1; done; echo "timed out: $1 -> $2" >&2; sc show "$1" -p ActiveState -p SubState -p Result >&2; return 1; }

# EnvironmentFile content stays literal: neither % specifiers nor $VAR.
printf '%s\n' 'FROM_FILE=%t/raw' 'FROM_DOLLAR=$HOME/raw' >"$root/envfile"

printf '%s\n' '[Service]' 'Type=oneshot' 'RemainAfterExit=yes' \
    'Environment=FOO=%t/bar' \
    'Environment=PCT=100%%' \
    'Environment=DOLLAR=$HOME/x' \
    'Environment=NAME=%n' \
    "EnvironmentFile=$root/envfile" \
    "ExecStart=/bin/sh -c 'printf \"FOO=[%%s] PCT=[%%s] DOLLAR=[%%s] NAME=[%%s] FROM_FILE=[%%s] FROM_DOLLAR=[%%s]\\n\" \"\$FOO\" \"\$PCT\" \"\$DOLLAR\" \"\$NAME\" \"\$FROM_FILE\" \"\$FROM_DOLLAR\" >$root/env.out'" \
    >"$units/envspec.service"

# Exec* command lines: % specifiers expand, $VAR expands from the unit env.
# The ":" no-expansion prefix applies to the executable token only (verified
# against systemd 257: an argument-position ":$VAR" stays fully literal).
printf '%s\n' '[Service]' 'Type=oneshot' \
    'Environment=CMDVAR=fromenv' \
    "ExecStart=/bin/sh -c 'printf \"A=[%%s] B=[%%s]\\n\" \"\$0\" \"\$1\" >$root/cmd.out' %t/arg \$CMDVAR" \
    "ExecStart=:/bin/sh -c 'printf \"C=[%%s]\\n\" \"\$1\" >>$root/cmd.out' sh \$CMDVAR" \
    >"$units/cmdspec.service"

# WorkingDirectory= resolves specifiers (%p = unit prefix).
printf '%s\n' '[Service]' 'Type=oneshot' \
    "WorkingDirectory=$root/wd-%p" \
    "ExecStart=/bin/sh -c 'pwd >$root/wd.out'" \
    >"$units/wdspec.service"

"$binary" --test-mode --unit-path="$units" >"$root/daemon.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
test -S /run/systemd/private

sc start envspec.service
wait_state envspec.service active
wait_for 50 "$root/env.out"
grep -q 'FOO=\[/run/bar\]' "$root/env.out"
grep -q 'PCT=\[100%\]' "$root/env.out"
grep -q 'DOLLAR=\[\$HOME/x\]' "$root/env.out"
grep -q 'NAME=\[envspec.service\]' "$root/env.out"
grep -q 'FROM_FILE=\[%t/raw\]' "$root/env.out"
grep -q 'FROM_DOLLAR=\[\$HOME/raw\]' "$root/env.out"

# show/busctl report the load-time expanded assignments, like upstream.
sc show envspec.service -p Environment | grep -q 'FOO=/run/bar'
sc show envspec.service -p Environment | grep -q 'PCT=100%'
sc show envspec.service -p Environment | grep -qv '100%%'
bc get-property org.freedesktop.systemd1 \
   /org/freedesktop/systemd1/unit/envspec_2eservice \
   org.freedesktop.systemd1.Service Environment | grep -q '"FOO=/run/bar"'

sc start cmdspec.service
wait_for 50 "$root/cmd.out"
for _ in $(seq 1 50); do grep -q 'C=' "$root/cmd.out" && break; sleep 0.1; done
grep -q 'A=\[/run/arg\]' "$root/cmd.out"
grep -q 'B=\[fromenv\]' "$root/cmd.out"
grep -q 'C=\[\$CMDVAR\]' "$root/cmd.out"

sc start wdspec.service
wait_for 50 "$root/wd.out"
test "$(cat "$root/wd.out")" = "$root/wd-wdspec"

echo "m1-specifiers: OK"
