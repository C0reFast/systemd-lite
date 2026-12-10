#!/usr/bin/env bash
# Exercise job completion, required dependencies and local account lookup
# through real systemctl and busctl clients.
set -euo pipefail

if [[ "${SL_IN_NS:-}" != 1 && "${SL_NO_NS:-}" != 1 ]]; then
    exec unshare --user --map-root-user --pid --fork --mount-proc \
        env SL_IN_NS=1 bash "$0" "$@"
fi
[[ "${SL_NO_NS:-}" = 1 ]] || mount -t tmpfs tmpfs /run

binary=$(realpath "${1:?}")
root=$(mktemp -d)
cleanup() {
    if [[ -n "${daemon_pid:-}" ]]; then
        kill -KILL "$daemon_pid" 2>/dev/null || true
        wait "$daemon_pid" 2>/dev/null || true
    fi
    if [[ "${SL_NO_NS:-}" = 1 && -e "$root/passwd.original" ]]; then
        cat "$root/passwd.original" >/etc/passwd
    fi
    rm -rf "$root"
}
trap cleanup EXIT
units="$root/units"
mkdir -p "$units" "$root/home"
cp /etc/passwd "$root/passwd.original"
if [[ "${SL_NO_NS:-}" != 1 ]]; then
    cp "$root/passwd.original" "$root/passwd"
    mount --bind "$root/passwd" /etc/passwd
fi
printf 'sl-m12-known:x:%s:%s:Test Account:%s:/bin/sh\n' "$(id -u)" "$(id -g)" "$root/home" >>/etc/passwd
printf 'sl-m12:x:%s:%s::%s:/bin/sh\n' "$(id -u)" "$(id -g)" "$root/home" >>/etc/passwd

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
for account in sl-m12-known sl-m12; do
    printf '%s\n' '[Service]' 'Type=oneshot' "User=$account" 'WorkingDirectory=~' \
        "ExecStart=/bin/sh -c 'pwd >$root/$account.pwd'" >"$units/$account.service"
done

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

expect_failure reload demo.service
sc start demo.service
touch "$root/fail-start"
expect_failure restart demo.service
unlink "$root/fail-start"
sc start demo.service
sc restart demo.service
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
jobs=$(bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 org.freedesktop.systemd1.Manager ListJobs)
if [[ "$jobs" != 'a(usssoo) 0' ]]; then
    echo "Expected an empty job list, got $jobs" >&2
    fails=1
fi
exit "$fails"
