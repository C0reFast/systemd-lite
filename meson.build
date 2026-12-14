project('systemd-lite', 'c',
        version: '0.2.0',
        license: 'LGPL-2.1-or-later',
        default_options: ['c_std=gnu11', 'warning_level=2', 'werror=true'],
        meson_version: '>=0.61.0')

cc = meson.get_compiler('c')
python = find_program('python3')
gperf = find_program('gperf')
awk = find_program('awk')
bash = find_program('bash')
cpp = ' '.join(cc.cmd_array() + ['-E'])

vendor = meson.current_source_dir() / 'vendor/systemd'
conf = configuration_data()
conf.set('_GNU_SOURCE', 1)
conf.set('__SANE_USERSPACE_TYPES__', true)
conf.set('_LARGEFILE64_SOURCE', 1)
conf.set('PROJECT_VERSION', 257)
conf.set_quoted('PROJECT_VERSION_FULL', '257')
conf.set_quoted('SYSTEMD_LITE_VERSION', meson.project_version())
conf.set_quoted('PROJECT_URL', 'https://github.com/systemd/systemd')
conf.set_quoted('VERSION_TAG', '257-lite')
conf.set_quoted('RELATIVE_SOURCE_PATH', '.')
conf.set10('BUILD_MODE_DEVELOPER', get_option('debug'))
conf.set10('LOG_MESSAGE_VERIFICATION', false)
conf.set10('SD_BOOT', false)
conf.set10('HAVE_SPLIT_BIN', true)
conf.set10('ENABLE_EFI', false)
conf.set10('ENABLE_IDN', false)
conf.set10('ENABLE_GSHADOW', false)
conf.set10('ENABLE_COMPAT_MUTABLE_UID_BOUNDARIES', false)
conf.set10('ENABLE_DEBUG_HASHMAP', false)
conf.set10('ENABLE_DEBUG_SIPHASH', false)
conf.set10('ENABLE_IMA', false)
conf.set10('ENABLE_IPE', false)
conf.set10('ENABLE_SMACK', false)
conf.set10('ENABLE_UTMP', false)
conf.set10('BPF_FRAMEWORK', false)
conf.set('DEFAULT_TIMEOUT_SEC', 90)
conf.set('DEFAULT_USER_TIMEOUT_SEC', 90)
conf.set('SYSTEM_ALLOC_UID_MIN', 1)
conf.set('SYSTEM_UID_MAX', 999)
conf.set('SYSTEM_ALLOC_GID_MIN', 1)
conf.set('SYSTEM_GID_MAX', 999)
conf.set('DYNAMIC_UID_MIN', 61184)
conf.set('DYNAMIC_UID_MAX', 65519)
conf.set('CONTAINER_UID_BASE_MIN', 0x00080000)
conf.set('CONTAINER_UID_BASE_MAX', 0x6FFF0000)
conf.set('TIME_EPOCH', 1731539200)
conf.set('CLOCK_VALID_RANGE_USEC_MAX', 157680000000000)
conf.set('DEFAULT_COMPRESSION', 'COMPRESSION_NONE')
conf.set('HIGH_RLIMIT_NOFILE', 524288)
conf.set_quoted('FALLBACK_HOSTNAME', 'localhost')
conf.set_quoted('DEFAULT_USER_SHELL', '/bin/sh')
conf.set_quoted('DEFAULT_USER_SHELL_NAME', 'sh')
conf.set_quoted('NOBODY_USER_NAME', 'nobody')
conf.set_quoted('NOBODY_GROUP_NAME', 'nobody')
conf.set_quoted('NOLOGIN', '/usr/sbin/nologin')
conf.set_quoted('SYSTEM_CONFIG_UNIT_DIR', '/etc/systemd/system')
conf.set_quoted('SYSTEM_DATA_UNIT_DIR', '/usr/lib/systemd/system')
conf.set_quoted('USER_CONFIG_UNIT_DIR', '/etc/systemd/user')
conf.set_quoted('USER_DATA_UNIT_DIR', '/usr/lib/systemd/user')
conf.set_quoted('SYSTEMD_BINARY_PATH', '/usr/lib/systemd/systemd')
conf.set_quoted('SYSTEMCTL_BINARY_PATH', '/usr/bin/systemctl')

foreach type : ['dev_t', 'ino_t', 'rlim_t', 'time_t']
        conf.set('SIZEOF_' + type.to_upper().underscorify(), cc.sizeof(type, prefix: '#include <sys/types.h>\n#include <sys/resource.h>'))
endforeach
conf.set('SIZEOF_TIMEX_MEMBER', cc.sizeof('typeof(((struct timex *)0)->freq)', prefix: '#include <sys/timex.h>'))
conf.set_quoted('LONG_MAX_STR', '9223372036854775807')
conf.set('GPERF_LEN_TYPE', 'size_t')

foreach header : [
        'crypt.h', 'linux/ioprio.h', 'linux/memfd.h', 'linux/time_types.h',
        'sys/auxv.h', 'sys/sdt.h', 'threads.h', 'valgrind/memcheck.h',
        'valgrind/valgrind.h', 'sys/capability.h',
]
        conf.set10('HAVE_' + header.underscorify().to_upper(), cc.has_header(header))
endforeach

foreach symbol : [
        ['reallocarray', '#include <stdlib.h>'],
        ['secure_getenv', '#include <stdlib.h>'],
        ['__secure_getenv', '#include <stdlib.h>'],
        ['explicit_bzero', '#include <string.h>'],
        ['mallinfo', '#include <malloc.h>'],
        ['mallinfo2', '#include <malloc.h>'],
        ['fchmodat2', '#include <sys/stat.h>'],
        ['pivot_root', '#include <unistd.h>'],
        ['ioprio_get', '#include <unistd.h>'],
        ['ioprio_set', '#include <unistd.h>'],
        ['memfd_create', '#include <sys/mman.h>'],
        ['getrandom', '#include <sys/random.h>'],
        ['gettid', '#include <unistd.h>'],
        ['name_to_handle_at', '#include <fcntl.h>'],
        ['setns', '#include <sched.h>'],
        ['renameat2', '#include <stdio.h>'],
        ['kcmp', '#include <linux/kcmp.h>'],
        ['keyctl', '#include <keyutils.h>'],
        ['copy_file_range', '#include <unistd.h>'],
        ['bpf', '#include <linux/bpf.h>'],
        ['statx', '#include <sys/stat.h>'],
        ['set_mempolicy', '#include <numaif.h>'],
        ['get_mempolicy', '#include <numaif.h>'],
        ['pidfd_send_signal', '#include <signal.h>'],
        ['pidfd_open', '#include <sys/syscall.h>'],
        ['rt_sigqueueinfo', '#include <signal.h>'],
        ['rt_tgsigqueueinfo', '#include <signal.h>'],
        ['execveat', '#include <unistd.h>'],
        ['close_range', '#include <unistd.h>'],
        ['mount_setattr', '#include <sys/mount.h>'],
        ['open_tree', '#include <sys/mount.h>'],
        ['move_mount', '#include <sys/mount.h>'],
        ['fsopen', '#include <sys/mount.h>'],
        ['fsconfig', '#include <sys/mount.h>'],
        ['fsmount', '#include <sys/mount.h>'],
        ['getdents64', '#include <dirent.h>'],
        ['sched_setattr', '#include <sched.h>'],
]
        conf.set10('HAVE_' + symbol[0].to_upper(), cc.has_function(symbol[0], prefix: symbol[1], args: '-D_GNU_SOURCE'))
endforeach

foreach type : [
        ['struct dirent64', '#include <dirent.h>'],
        # missing_sched.h uses the libc header and supplies its own fallback.
        ['struct sched_attr', '#include <sched.h>'],
        ['struct statx', '#include <sys/stat.h>'],
        # Probe with <linux/mount.h>, matching the TUs that use struct
        # mount_attr: RHEL 9 backported it into <linux/mount.h> (pulled in
        # by <linux/fs.h>), while <sys/mount.h> gained it only in glibc 2.36.
        ['struct mount_attr', '#include <sys/mount.h>\n#include <linux/mount.h>'],
        ['char32_t', '#include <uchar.h>'],
        ['char16_t', '#include <uchar.h>'],
]
        conf.set10('HAVE_' + type[0].underscorify().to_upper(), cc.has_type(type[0], prefix: type[1], args: '-D_GNU_SOURCE'))
endforeach

foreach optional : [
        'PAM', 'AUDIT', 'SELINUX', 'APPARMOR', 'SECCOMP', 'GCRYPT', 'GNUTLS',
        'OPENSSL', 'ACL', 'BLKID', 'LIBCURL', 'ELFUTILS', 'LIBFIDO2',
        'LIBIDN2', 'LIBIDN', 'LIBIPTC', 'KMOD', 'LIBCRYPTSETUP',
        'LIBCRYPTSETUP_PLUGINS', 'LIBFDISK', 'PCRE2', 'PWQUALITY', 'P11KIT',
        'QRENCODE', 'TPM2', 'BZIP2', 'LZ4', 'XZ', 'ZLIB', 'ZSTD',
        'VMLINUX_H', 'XKBCOMMON', 'SYSV_COMPAT', 'LIBARCHIVE', 'GLIB', 'DBUS',
]
        conf.set10('HAVE_' + optional, false)
endforeach
conf.set10('HAVE_EPOLL_PWAIT2', cc.has_function('epoll_pwait2', prefix: '#include <sys/epoll.h>', args: '-D_GNU_SOURCE'))
conf.set10('HAVE_PIDFD_SPAWN', cc.has_function('pidfd_spawn', prefix: '#include <spawn.h>', args: '-D_GNU_SOURCE'))
conf.set10('HAVE_PIDFD_OPEN', cc.has_header_symbol('sys/pidfd.h', 'pidfd_open', args: '-D_GNU_SOURCE'))
conf.set10('HAVE_WSTRINGOP_TRUNCATION', cc.has_argument('-Wstringop-truncation'))
conf.set10('USE_SYS_RANDOM_H', cc.has_header('sys/random.h'))
conf.set10('WANT_LINUX_STAT_H', cc.has_header('linux/stat.h'))
conf.set10('WANT_LINUX_FS_H', cc.has_header('linux/fs.h'))

config_h = configure_file(output: 'config.h', configuration: conf)
version_h = configure_file(input: 'vendor/systemd/src/version/version.h.in',
                           output: 'version.h',
                           configuration: {'VCS_TAG': ''})

vendor_c_args = ['-include', meson.current_build_dir() / 'config.h',
                 '-I' + meson.current_build_dir(),
                 '-I' + meson.current_build_dir() / 'vendor-build',
                 '-fvisibility=default', '-Wno-unused-parameter',
                 '-Wno-missing-field-initializers', '-Wno-sign-compare',
                 '-Wno-type-limits', '-Wno-unused-function']
# Compatibility diagnostics from the pinned sources and generated errno table.
vendor_c_args += cc.get_supported_arguments(
        '-Wno-discarded-qualifiers', '-Wno-nonnull-compare',
        '-Wno-override-init', '-Wno-unterminated-string-initialization')
vendor_includes = include_directories(
        # Vendored libcap headers so the build never needs libcap-devel.
        'vendor/libcap/libcap/include',
        'vendor/systemd/src/basic',
        'vendor/systemd/src/fundamental',
        'vendor/systemd/src/systemd',
        'vendor/systemd/src/shared',
        'vendor/systemd/src/libsystemd',
        'vendor/systemd/src/libsystemd/sd-bus',
        'vendor/systemd/src/libsystemd/sd-event',
        'vendor/systemd/src/libsystemd/sd-id128')

subdir('vendor-build')
subdir('src')
subdir('tests')
