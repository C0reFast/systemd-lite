# libcap 2.69 library core (BSD-3-Clause OR GPL-2.0-only), vendored as
# source because RHEL does not ship libcap.a and the release binary must
# be fully static. Only what systemd's capability-util.c needs is built;
# see README.md for provenance and the recorded local patch.

libcap_includes = include_directories('libcap/include')

libcap_sources = files(
        'libcap/cap_alloc.c',
        'libcap/cap_extint.c',
        'libcap/cap_file.c',
        'libcap/cap_flag.c',
        'libcap/cap_proc.c',
        'libcap/cap_text.c',
)

makenames = executable('libcap-makenames',
        'libcap/_makenames.c',
        include_directories: libcap_includes,
        c_args: ['-include', meson.project_build_root() / 'config.h'],
        build_by_default: false)

cap_names_h = custom_target('libcap-cap_names.h',
        output: 'cap_names.h',
        command: [makenames],
        capture: true)

libcap = static_library('cap',
        libcap_sources, cap_names_h,
        include_directories: libcap_includes,
        c_args: ['-D_GNU_SOURCE', '-include', meson.project_build_root() / 'config.h',
                 '-Wno-unused-parameter'],
        build_by_default: false)

libcap_dep = declare_dependency(link_with: libcap)
