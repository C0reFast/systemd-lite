manager_sources = files(
        'main.c',
        'unit.c',
        'manager.c',
        'job.c',
        'dbus.c',
        'daemon.c',
        'config.c',
        'socket-util-lite.c',
        'user-util-lite.c')

systemd_lite = executable('systemd-lite',
        manager_sources,
        dependencies: vendor_dep.as_system('system'),
        override_options: ['werror=true'],
        c_args: ['-include', meson.current_build_dir() / '../config.h'],
        link_args: ['-static', '-Wl,--gc-sections'],
        install: true)
