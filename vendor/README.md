# Vendored third-party source

`systemd/` contains an unmodified source export of the revision recorded in
`REVISION`. Only the protocol libraries and required parsing/helper code are
built by this project; the full systemd core is deliberately not imported.

The upstream copyright notices and SPDX headers remain in each source file.
The LGPL-2.1-or-later license and the upstream license texts are retained under
`systemd/`. The private archives produced by this repository's Meson build are
not installed as shared libraries.

`libcap/` contains the libcap 2.69 library core sources (BSD-3-Clause OR
GPL-2.0-only, used under BSD-3-Clause), needed at link time by systemd's
capability-util.c. See `libcap/README.md` for provenance and the one
recorded local patch (CVE-2026-4878 fix in cap_file.c).
