# Vendored libcap (library core only)

Upstream: libcap 2.69, https://git.kernel.org/pub/scm/libs/libcap/libcap.git
Source of this export: the RHEL 10 source RPM `libcap-2.69-7.el10_2.1`
(SHA-256 of the src.rpm: 690319ad324656ce9ab9592acf9ed534e7884b412ee4392cae165ea7b3e1a680;
SHA-256 of the pristine upstream tarball libcap-2.69.tar.gz:
3a99ec26452e328e0ea408efd67096ef914f4ee4788fa8e8e21f214e2bd670b9).

Only the sources needed by systemd's `capability-util.c` are imported:
the six library core translation units, `_makenames.c` (build-time name
table generator), the internal/private headers, and the license text.
No tools, no pam_cap, no Go bindings, no libpsx, no prebuilt binaries.

Local modification (recorded per the vendor policy):

- `libcap/cap_file.c`: upstream commit 286ace1259992bd0c5d9016715833f2e148ac596
  ("Address a potential TOCTOU race condition in cap_set_file()",
  CVE-2026-4878), as shipped in the RHEL 10 package. The progs/quicktest.sh
  part of that patch is not imported (tools are out of scope).

License: BSD-3-Clause OR GPL-2.0-only; see `License`. This project uses it
under BSD-3-Clause. Upstream copyright notices remain in each source file.
