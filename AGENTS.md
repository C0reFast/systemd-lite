# AGENTS.md

- Protocol details come from `vendor/systemd` and
  `vendor/systemd/man/org.freedesktop.systemd1.xml`. Do not invent signatures,
  error names, object paths, or socket paths from memory.
- Write black-box acceptance tests with real `systemctl` and `busctl` before
  implementing each milestone. Do not mock the D-Bus protocol.
- Run all tests inside a container (or the tests' user+PID namespace wrapper);
  never let a test touch or interfere with the host environment.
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
