# AGENTS.md

- For every code change, have a separate subagent independently review the
  actual changes and tests before committing. Resolve findings and have any
  follow-up changes reviewed before committing.
- Follow the [systemd coding style](docs/SYSTEMD_CODING_STYLE.md) when writing
  or reviewing project C code. Use `PascalCase` for project struct types and
  `snake_case` for functions and variables. Preserve protocol-defined names.
  Project-specific requirements in this file take precedence. The guide is a
  verbatim copy of upstream `docs/CODING_STYLE.md` at the systemd revision in
  `vendor/REVISION`. Refresh it when updating that pin.
- Protocol details come from `vendor/systemd` and
  `vendor/systemd/man/org.freedesktop.systemd1.xml`. Do not invent signatures,
  error names, object paths, or socket paths from memory.
- Write black-box acceptance tests with real `systemctl` and `busctl` before
  implementing each milestone. Do not mock the D-Bus protocol.
- Run all tests in disposable containers, including tests launched by Meson
  and static-link checks. Test scripts must refuse direct host execution.
  If the runtime or image is unavailable, fail without running on the host.
- Stable container test method (use this for every full verification):
  `ninja -C build && bash tests/container-all.sh`. It runs the whole
  acceptance suite inside AlmaLinux 9/10, Rocky Linux 9/10, and Debian 13
  containers. Each image covers the black-box scripts, static linking,
  PID 1 cold boot, distro system-bus boot, unprivileged USER boot, and real
  systemctl/busctl client compatibility. Test fixtures build from the runtime
  stages in `examples/`.
  - Docker is preferred (`tests/container-lib.sh` picks docker, else rootless
    podman with `--cgroups=disabled --cgroup-manager=cgroupfs
    --events-backend=file`; plain rootless podman fails because host systemd
    denies cgroup delegation to crun). Override with `SL_CONTAINER_RUNTIME`.
  - Use `tests/container-test.sh` for individual black-box and static-link
    checks. Each invocation starts a fresh container with networking disabled.
  - Mount the static binary and `tests/` read-only; never mount host /run,
    the host bus, or host unit directories. Container-mode tests must not
    scan distro unit dirs either: pass `--unit-path=` at a self-contained
    test topology (see m4-user.sh).
  - When a test topology includes a socket unit, include its service too
    (e.g. dbus.socket + dbus.service with `Sockets=`) and let the manager
    socket-activate it; a second launcher binding the same path races the
    manager's bind and dies with EADDRINUSE (see m4-user.sh).
  - dbus-broker needs a non-empty `/etc/machine-id` and a bound
    `/run/systemd/journal/socket`; seed/bind them inside the container only,
    and unlink stale socket inodes before binding so reruns in one
    container stay clean.
  - Never call glibc `getpwnam/getpwuid/getgrnam` (or their `_r` variants)
    from the manager: they dlopen NSS modules (distro nsswitch lists `sss`,
    absent in minimal images -> SIGFPE). Use `src/user-util-lite.h`
    (/etc/passwd, /etc/group only).
- Keep clean builds free of compiler and linker warnings. Treat compiler
  warnings as errors for project code and linker warnings as errors for the
  executable. Fix warnings in project sources and scope any
  compatibility flags to the affected read-only vendored code.
- Do not add runtime dynamic dependencies or `dlopen`. Verify static linking
  after every implementation change.
- Ignore unsupported/non-goal unit settings with one warning per setting; do not
  reject an otherwise valid unit.
- Treat `vendor/` as read-only. Any exception needs a separate documented reason;
  changing the pinned vendor version is an explicit task.
- Keep the manager in C11 and build it with Meson. Do not import all of
  `src/core` or depend on `libsystemd-shared`.
- PID 1 shutdown means stopping managed services and exiting, never calling
  `reboot(2)`.
