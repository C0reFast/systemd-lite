# Compatibility contract

The authoritative interface description is
`vendor/systemd/man/org.freedesktop.systemd1.xml`, backed by the implementation
in `vendor/systemd/src/libsystemd/sd-bus` and the pinned systemd client code.

## Scope

Supported unit types are service, target, socket, timer, and path. Services
cover simple, exec, forking, notify, and oneshot execution; ordered start/stop
hooks; restart policies; start/stop timeouts; environment; and working
directories. Dependencies cover After, Before, Requires, Wants, and Conflicts.

cgroups, namespaces, mounts, device management, network configuration, host
clock/hostname management, reboot syscalls, polkit, SELinux, and PAM are outside
the scope. Parsing a non-goal setting emits one warning and leaves the unit
loadable. No resource controller or cgroup process enumeration is emulated.

## Manager API

The manager is exported as `org.freedesktop.systemd1` at
`/org/freedesktop/systemd1`, interface
`org.freedesktop.systemd1.Manager`. The minimum methods are:

- GetUnit, LoadUnit
- StartUnit, StopUnit, RestartUnit, ReloadUnit, TryRestartUnit
- ListUnits, ListUnitsByPatterns, ListUnitFiles, GetUnitFileState
- GetUnitProcesses, Subscribe, Unsubscribe, Reload

Unimplemented methods return
`org.freedesktop.DBus.Error.UnknownMethod`. Client compatibility must come from
that protocol behavior, not from inspecting the client's Version string.

Job semantics follow the pinned `src/core/job.c` and `src/core/transaction.c`:
identical pending requests coalesce; a restart absorbs an earlier start/stop
request and completes only after the stop-start sequence settles; a conflicting
request replaces the pending job and the displaced client receives
`JobRemoved` with result `canceled`. `TryRestartUnit` on an inactive unit
installs an immediately-completing no-op job. `ReloadUnit` without `ExecReload`
fails with `org.freedesktop.systemd1.JobTypeNotApplicable`.

On direct connections the manager answers the small
`org.freedesktop.DBus` driver subset used by clients (Hello, AddMatch,
RequestName, ListNames, GetId, ...). `org.freedesktop.DBus.Monitoring.BecomeMonitor`
is accepted and followed by a `NameLost` signal for the caller's synthetic
unique name, so `busctl monitor` works against `/run/systemd/private`.

Unit paths are `/org/freedesktop/systemd1/unit/<bus_label_escape(name)>`.
Every unit implements Unit plus its type-specific interface and standard
Properties.Get/GetAll/PropertiesChanged. `GetAll("")` returns properties from
all implemented interfaces. An object lookup loads a unit on demand and exposes
not-found state when no fragment exists.

Unavailable accounting values use their documented unavailable sentinel,
normally UINT64_MAX. ControlGroup is a synthetic identifier only.
GetUnitProcesses returns `a(sus)` from the manager's internal process table.

## Endpoints

System scope:

- `/run/systemd/private`: direct manager protocol, SO_PEERCRED restricted to
  the manager UID or UID 0
- `/run/dbus/system_bus_socket`: external bus supplied by dbus-broker; the
  manager connects as a client and owns `org.freedesktop.systemd1`
- `/run/systemd/notify`: sd_notify datagrams

User scope:

- `$XDG_RUNTIME_DIR/systemd/private`
- `$XDG_RUNTIME_DIR/bus`
- `$XDG_RUNTIME_DIR/systemd/notify`

The same binary implements both scopes. User scope never falls back to system
unit directories or system sockets.

## Acceptance

Black-box tests invoke real systemctl and busctl. They cover status, show,
show -p, start, stop, restart, list-units, list-unit-files, daemon-reload, and
their user-scope equivalents. Container tests run unprivileged with no cgroup
management and exercise PID 1 orphan reaping and graceful SIGTERM shutdown.
The release matrix covers AlmaLinux 9 and AlmaLinux 10 clients. Static linking
is checked with both `ldd` and ELF dynamic-section inspection.
