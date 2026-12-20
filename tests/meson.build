container_test = files('container-test.sh')

test('static-linking',
     bash,
     args: [container_test, systemd_lite, 'static-check'],
     suite: 'build')

test('m1-cli',
     bash,
     args: [container_test, systemd_lite, 'm1-cli'],
     suite: 'black-box',
     timeout: 60)

test('m1-service',
     bash,
     args: [container_test, systemd_lite, 'm1-service'],
     suite: 'black-box',
     timeout: 180)

test('m1-specifiers',
     bash,
     args: [container_test, systemd_lite, 'm1-specifiers'],
     suite: 'black-box',
     timeout: 60)

test('m1-daemon',
     bash,
     args: [container_test, systemd_lite, 'm1-daemon'],
     suite: 'black-box',
     timeout: 120)

test('m2-dbus',
     bash,
     args: [container_test, systemd_lite, 'm2-dbus'],
     suite: 'black-box',
     timeout: 180)

test('m3-activation',
     bash,
     args: [container_test, systemd_lite, 'm3-activation'],
     suite: 'black-box',
     timeout: 180)

test('m4-user',
     bash,
     args: [container_test, systemd_lite, 'm4-user'],
     suite: 'black-box',
     timeout: 180)

test('m5-timer-path',
     bash,
     args: [container_test, systemd_lite, 'm5-timer-path'],
     suite: 'black-box',
     timeout: 180)

test('m6-install',
     bash,
     args: [container_test, systemd_lite, 'm6-install'],
     suite: 'black-box',
     timeout: 180)

test('m7-socket-boot',
     bash,
     args: [container_test, systemd_lite, 'm7-socket-boot'],
     suite: 'black-box',
     timeout: 180)

test('m8-usability',
     bash,
     args: [container_test, systemd_lite, 'm8-usability'],
     suite: 'black-box',
     timeout: 180)

test('m9-transient',
     bash,
     args: [container_test, systemd_lite, 'm9-transient'],
     suite: 'black-box',
     timeout: 240)

test('m10-kill',
     bash,
     args: [container_test, systemd_lite, 'm10-kill'],
     suite: 'black-box',
     timeout: 120)

test('m11-restart',
     bash,
     args: [container_test, systemd_lite, 'm11-restart'],
     suite: 'black-box',
     timeout: 120)
test('m12-jobs-credentials',
     bash,
     args: [container_test, systemd_lite, 'm12-jobs-credentials'],
     suite: 'black-box',
     timeout: 120)

test('m13-lifecycle',
     bash,
     args: [container_test, systemd_lite, 'm13-lifecycle'],
     suite: 'black-box',
     timeout: 120)

test('m14-review',
     bash,
     args: [container_test, systemd_lite, 'm14-review'],
     suite: 'black-box',
     timeout: 120)

test('m15-boundaries',
     bash,
     args: [container_test, systemd_lite, 'm15-boundaries'],
     suite: 'black-box',
     timeout: 120)

foreach name : ['m16-stress', 'm17-concurrency', 'm18-semantics', 'm19-features', 'm21-transactions', 'm22-adoption', 'm23-notify', 'm24-restore', 'm25-conditions', 'm26-directories', 'm27-hooks', 'm28-transient', 'm29-management', 'm30-limits', 'm32-reliability', 'm36-config', 'm39-trigger', 'm43-journal', 'm44-expansion', 'm45-symlinks', 'm46-slices', 'm47-recovery', 'm48-notify', 'm49-execution', 'm50-supervision', 'm51-index', 'm53-upgrade', 'm54-fds', 'm61-diagnostics', 'm59-snapshot', 'm56-extend', 'm57-watchdog', 'm58-exited', 'm55-pressure',
                'm63-assert', 'm64-offline', 'm65-deadline', 'm66-reloading', 'm67-consumed', 'm68-boot', 'm69-resources', 'm71-lifecycle']
    test(name,
         bash,
         args: [container_test, systemd_lite, name],
         suite: 'black-box',
         timeout: 180)
endforeach
