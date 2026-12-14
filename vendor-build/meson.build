# libcap 2.69 library core (BSD-3-Clause OR GPL-2.0-only), vendored as
# source because RHEL does not ship libcap.a and the release binary must
# be fully static. Only what systemd's capability-util.c needs is built;
# see vendor/libcap/README.md for provenance and the recorded local patch.

libcap_includes = include_directories('../vendor/libcap/libcap/include')

libcap_sources = files(
        '../vendor/libcap/libcap/cap_alloc.c',
        '../vendor/libcap/libcap/cap_extint.c',
        '../vendor/libcap/libcap/cap_file.c',
        '../vendor/libcap/libcap/cap_flag.c',
        '../vendor/libcap/libcap/cap_proc.c',
        '../vendor/libcap/libcap/cap_text.c',
)

makenames = executable('libcap-makenames',
        '../vendor/libcap/libcap/_makenames.c',
        include_directories: libcap_includes,
        native: true,
        build_by_default: false)

cap_names_h = custom_target('libcap-cap_names.h',
        output: 'cap_names.h',
        command: [makenames],
        capture: true)

libcap = static_library('cap',
        libcap_sources, cap_names_h,
        include_directories: libcap_includes,
        c_args: ['-D_GNU_SOURCE', '-include', meson.project_build_root() / 'config.h',
                 '-Wno-unused-parameter', '-Wno-sign-compare',
                 '-Wno-implicit-fallthrough'] + cc.get_supported_arguments('-Wno-old-style-declaration'),
        build_by_default: false)

libcap_dep = declare_dependency(link_with: libcap)

basic_names = [
        'MurmurHash2.c', 'af-list.c', 'alloc-util.c', 'architecture.c',
        'argv-util.c', 'arphrd-util.c', 'audit-util.c', 'btrfs.c', 'build.c',
        'build-path.c', 'bus-label.c', 'cap-list.c', 'capability-util.c',
        'cgroup-util.c', 'chase.c', 'chattr-util.c', 'compress.c',
        'conf-files.c', 'confidential-virt.c', 'devnum-util.c',
        'dirent-util.c', 'efivars.c', 'env-file.c', 'env-util.c',
        'errno-list.c', 'escape.c', 'ether-addr-util.c', 'extract-word.c',
        'fd-util.c', 'fileio.c', 'filesystems.c', 'format-ifname.c',
        'format-util.c', 'fs-util.c', 'glob-util.c', 'glyph-util.c',
        'gunicode.c', 'hash-funcs.c', 'hashmap.c', 'hexdecoct.c', 'hmac.c',
        'hostname-util.c', 'in-addr-util.c', 'initrd-util.c',
        'inotify-util.c', 'io-util.c', 'ioprio-util.c', 'iovec-util.c',
        'iovec-wrapper.c', 'keyring-util.c', 'label.c', 'limits-util.c',
        'locale-util.c', 'lock-util.c', 'log.c', 'login-util.c',
        'memfd-util.c', 'memory-util.c', 'mempool.c', 'memstream-util.c',
        'mkdir.c', 'mountpoint-util.c', 'namespace-util.c', 'nulstr-util.c',
        'ordered-set.c', 'os-util.c', 'parse-util.c', 'path-util.c',
        'percent-util.c', 'pidref.c', 'prioq.c', 'proc-cmdline.c',
        'process-util.c', 'procfs-util.c', 'psi-util.c', 'random-util.c',
        'ratelimit.c', 'recurse-dir.c', 'replace-var.c', 'rlimit-util.c',
        'runtime-scope.c', 'sha256.c', 'sigbus.c', 'signal-util.c',
        'siphash24.c', 'socket-util.c', 'sort-util.c', 'stat-util.c',
        'strbuf.c', 'string-table.c', 'string-util.c', 'strv.c',
        'strxcpyx.c', 'sync-util.c', 'sysctl-util.c', 'syslog-util.c',
        'terminal-util.c', 'time-util.c', 'tmpfile-util.c',
        'uid-classification.c', 'uid-range.c', 'unit-def.c', 'unit-name.c',
        'user-util.c', 'utf8.c', 'virt.c', 'xattr-util.c',
]
basic_sources = []
foreach name : basic_names
        basic_sources += vendor / 'src/basic' / name
endforeach

fundamental_sources = files(
        '../vendor/systemd/src/fundamental/bootspec-fundamental.c',
        '../vendor/systemd/src/fundamental/chid-fundamental.c',
        '../vendor/systemd/src/fundamental/efivars-fundamental.c',
        '../vendor/systemd/src/fundamental/sha1-fundamental.c',
        '../vendor/systemd/src/fundamental/sha256-fundamental.c',
        '../vendor/systemd/src/fundamental/string-util-fundamental.c',
        '../vendor/systemd/src/fundamental/uki.c')

generated_headers = []
foreach item : [
        ['af', 'af', '', 'missing_socket.h'],
        ['arphrd', 'arphrd', 'ARPHRD_', 'linux/if_arp.h'],
        ['cap', 'capability', '', 'missing_capability.h'],
        ['errno', 'errno', '', 'missing_type.h'],
]
        stem = item[0]
        list_txt = custom_target(stem + '-list.txt',
                output: stem + '-list.txt',
                input: [vendor / 'src/basic' / ('generate-' + stem + '-list.sh'), config_h],
                command: [bash, '@INPUT0@', cpp, '@INPUT1@', vendor / 'src/basic' / item[3]],
                capture: true)
        gperf_file = custom_target(stem + '-from-name.gperf',
                input: list_txt,
                output: stem + '-from-name.gperf',
                command: [python, vendor / 'tools/generate-gperfs.py', item[1], item[2], '@INPUT@'],
                capture: true)
        generated_headers += custom_target(stem + '-from-name.h',
                input: gperf_file,
                output: stem + '-from-name.h',
                command: [gperf, '-L', 'ANSI-C', '-t', '--ignore-case',
                          '-N', 'lookup_' + item[1], '-H', 'hash_' + item[1] + '_name',
                          '-p', '-C', '@INPUT@'],
                capture: true)
        generated_headers += custom_target(stem + '-to-name.h',
                input: [vendor / 'src/basic' / (stem + '-to-name.awk'), list_txt],
                output: stem + '-to-name.h',
                command: [awk, '-f', '@INPUT0@', '@INPUT1@'],
                capture: true)
endforeach

filesystems_gperf = vendor / 'src/basic/filesystems-gperf.gperf'
generated_headers += custom_target('filesystems-gperf.h',
        input: filesystems_gperf,
        output: 'filesystems-gperf.h',
        command: [gperf, '@INPUT@', '--output-file', '@OUTPUT@'])
generated_headers += custom_target('filesystem-list.h',
        input: filesystems_gperf,
        output: 'filesystem-list.h',
        command: [python, vendor / 'src/basic/generate-filesystem-list.py', '@INPUT@'],
        capture: true)
generated_headers += custom_target('filesystem-switch-case.h',
        input: filesystems_gperf,
        output: 'filesystem-switch-case.h',
        command: [python, vendor / 'src/basic/generate-filesystem-switch-case.py', '@INPUT@'],
        capture: true)

libm = cc.find_library('m', required: false)
librt = cc.find_library('rt', required: false)
threads = dependency('threads')
libbasic = static_library('systemd-lite-basic',
        basic_sources, fundamental_sources, generated_headers, version_h,
        include_directories: vendor_includes,
        implicit_include_directories: false,
        c_args: vendor_c_args,
        dependencies: [libm, librt, threads],
        build_by_default: false)

protocol_names = [
        'sd-bus/bus-common-errors.c', 'sd-bus/bus-container.c',
        'sd-bus/bus-control.c', 'sd-bus/bus-convenience.c',
        'sd-bus/bus-creds.c', 'sd-bus/bus-dump.c', 'sd-bus/bus-error.c',
        'sd-bus/bus-internal.c', 'sd-bus/bus-introspect.c',
        'sd-bus/bus-kernel.c', 'sd-bus/bus-match.c',
        'sd-bus/bus-message.c', 'sd-bus/bus-objects.c',
        'sd-bus/bus-signature.c', 'sd-bus/bus-slot.c',
        'sd-bus/bus-socket.c', 'sd-bus/bus-track.c', 'sd-bus/bus-type.c',
        'sd-bus/sd-bus.c',
        'sd-event/event-util.c', 'sd-event/sd-event.c',
        'sd-daemon/sd-daemon.c',
        'sd-id128/id128-util.c', 'sd-id128/sd-id128.c',
]
protocol_sources = []
foreach name : protocol_names
        protocol_sources += vendor / 'src/libsystemd' / name
endforeach
libprotocol = static_library('systemd-lite-protocol',
        protocol_sources,
        include_directories: vendor_includes,
        implicit_include_directories: false,
        # bus-container reports its child error to the parent on a best-effort pipe.
        c_args: vendor_c_args + ['-Wno-unused-result'],
        link_with: libbasic,
        dependencies: [libm, librt, threads],
        build_by_default: false)

shared_sources = files(
        '../vendor/systemd/src/shared/bitmap.c',
        '../vendor/systemd/src/shared/calendarspec.c',
        '../vendor/systemd/src/shared/conf-parser.c',
        '../vendor/systemd/src/shared/dns-domain.c',
        '../vendor/systemd/src/shared/dropin.c',
        '../vendor/systemd/src/shared/exit-status.c',
        '../vendor/systemd/src/shared/in-addr-prefix-util.c',
        '../vendor/systemd/src/shared/ip-protocol-list.c',
        '../vendor/systemd/src/shared/specifier.c',
        '../vendor/systemd/src/shared/parse-helpers.c')
ip_list = custom_target('ip-protocol-list.txt',
        output: 'ip-protocol-list.txt',
        input: vendor / 'src/shared/generate-ip-protocol-list.sh',
        command: [bash, '@INPUT@', cpp],
        capture: true)
ip_gperf = custom_target('ip-protocol-from-name.gperf',
        input: ip_list,
        output: 'ip-protocol-from-name.gperf',
        command: [python, vendor / 'tools/generate-gperfs.py', 'ip_protocol', 'IPPROTO_', '@INPUT@'],
        capture: true)
ip_headers = [
        custom_target('ip-protocol-from-name.h',
                input: ip_gperf,
                output: 'ip-protocol-from-name.h',
                command: [gperf, '-L', 'ANSI-C', '-t', '--ignore-case',
                          '-N', 'lookup_ip_protocol', '-H', 'hash_ip_protocol_name',
                          '-p', '-C', '@INPUT@'],
                capture: true),
        custom_target('ip-protocol-to-name.h',
                input: [vendor / 'src/shared/ip-protocol-to-name.awk', ip_list],
                output: 'ip-protocol-to-name.h',
                command: [awk, '-f', '@INPUT0@', '@INPUT1@'],
                capture: true),
]
libunit = static_library('systemd-lite-unit',
        shared_sources, ip_headers,
        include_directories: [vendor_includes, include_directories('.')],
        implicit_include_directories: false,
        c_args: vendor_c_args,
        link_with: [libprotocol, libbasic],
        dependencies: [libm, librt, threads],
        build_by_default: false)

vendor_dep = declare_dependency(
        include_directories: vendor_includes,
        link_with: [libunit, libprotocol, libbasic],
        dependencies: [libm, librt, threads, libcap_dep],
        sources: [config_h, version_h, generated_headers, ip_headers])
