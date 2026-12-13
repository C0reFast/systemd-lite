manager_sources = files(
        'main.c',
        'unit.c',
        'manager.c',
        'serialize.c',
        'transaction.c',
        'path.c',
        'timer.c',
        'service.c',
        'service-kill.c',
        'service-exec.c',
        'socket.c',
        'job.c',
        'dbus.c',
        'dbus-transient.c',
        'dbus-manager.c',
        'dbus-unit.c',
        'dbus-service.c',
        'daemon.c',
        'config.c',
        'libc-lookup.c',
        'socket-util-lite.c',
        'user-util-lite.c')

lookup_wrap_args = []
foreach symbol : ['getpwnam', 'getpwuid', 'getgrnam', 'getgrgid',
                  'getpwnam_r', 'getpwuid_r', 'getgrnam_r', 'getgrgid_r',
                  'getaddrinfo', 'freeaddrinfo']
        lookup_wrap_args += ['-Wl,--wrap=' + symbol]
endforeach

systemd_lite = executable('systemd-lite',
        manager_sources,
        dependencies: vendor_dep.as_system('system'),
        override_options: ['werror=true'],
        c_args: ['-include', meson.current_build_dir() / '../config.h'],
        link_args: ['-static', '-Wl,--gc-sections', '-Wl,--emit-relocs', '-Wl,--fatal-warnings'] + lookup_wrap_args,
        install: true)
