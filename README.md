# systemd-lite

A statically linked C11 service manager for unprivileged, cgroup-less fat
containers. It provides the process-management subset of systemd needed by
unmodified `systemctl` and `systemctl --user`; it is not a full systemd
replacement.

See `AGENTS.md` for repository rules and `docs/COMPATIBILITY.md` for the
protocol and acceptance contract.

## Build

```sh
meson setup build
meson compile -C build
meson test -C build
```

The resulting `build/src/systemd-lite` has no dynamic ELF dependencies
(`tests/static-check.sh`). The protocol libraries are vendored from the pinned
systemd revision recorded in `vendor/REVISION`; they are not downloaded or
replaced during a build. The libcap library core needed by the vendored
`capability-util.c` is vendored as source under `vendor/libcap` (see its
README.md for provenance) and built statically, because RHEL does not ship
`libcap.a`.

## Running

```sh
# as container PID 1 (entrypoint): boots default.target / multi-user.target
/usr/lib/systemd-lite

# user scope, same binary
XDG_RUNTIME_DIR=/run/user/$UID /usr/lib/systemd-lite --user

# unprivileged local smoke run (non-PID-1)
systemd-lite --test-mode --unit-path=/path/to/units
```

`systemctl`, `systemctl --user` and `busctl` talk to the manager over
`/run/systemd/private` (or `$XDG_RUNTIME_DIR/systemd/private`); the manager
also owns `org.freedesktop.systemd1` on the container's dbus-broker bus when
one is present.

## Acceptance tests

`meson test -C build` runs the black-box suites against real
`systemctl`/`busctl` inside unprivileged user+PID namespaces:

- `m1-cli`, `m1-service`, `m1-daemon`: unit parsing/drop-ins, service state
  machine (simple/exec/forking/notify/oneshot, hooks, restart, timeouts,
  environment, working directory, `ExecReload` and `RELOADING=1`/`READY=1`
  self-reload), dependency ordering and `Conflicts`, orphan reaping,
  SIGTERM shutdown.
- `m2-dbus`: Manager/Unit API, `GetAll("")`, not-found semantics,
  `UnknownMethod` fallback.
- `m3-activation`: socket activation (`LISTEN_FDS`/`LISTEN_PID`), `sd_notify`
  via `systemd-notify`, target transactions.
- `m4-user`: `--user` scope with a real dbus-broker on `$XDG_RUNTIME_DIR/bus`.
- `m5-timer-path`: monotonic/calendar timers, `Persistent=` catch-up via
  stamp files (`/var/lib/systemd/timers`, removable on stop), `PathExists`,
  `PathChanged`, `DirectoryNotEmpty`.

Environment knobs for constrained test environments: `SL_NO_NS=1` skips the
user/PID namespace wrapper (run inside a container instead),
`SYSTEMD_LITE_RUNTIME` relocates the system-mode runtime root (default
`/run`), `SYSTEMD_LITE_DATA` relocates persistent timer stamps (default
`/var/lib`).

Container matrix (rootless podman, images pulled beforehand):

```sh
tests/matrix-container.sh build/src/systemd-lite   # AlmaLinux 9 (252) + 10 (257) clients
tests/pid1-container.sh   build/src/systemd-lite   # real PID 1 cold boot + shutdown
```
