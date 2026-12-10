test('static-linking',
     find_program('static-check.sh'),
     args: systemd_lite,
     suite: 'build')

test('m1-cli',
     find_program('m1-cli.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 60)

test('m1-service',
     find_program('m1-service.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m1-specifiers',
     find_program('m1-specifiers.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 60)

test('m1-daemon',
     find_program('m1-daemon.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 120)

test('m2-dbus',
     find_program('m2-dbus.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m3-activation',
     find_program('m3-activation.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m4-user',
     find_program('m4-user.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m5-timer-path',
     find_program('m5-timer-path.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m6-install',
     find_program('m6-install.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m7-socket-boot',
     find_program('m7-socket-boot.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m8-usability',
     find_program('m8-usability.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 180)

test('m9-transient',
     find_program('m9-transient.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 240)

test('m10-kill',
     find_program('m10-kill.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 120)

test('m11-restart',
     find_program('m11-restart.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 120)
test('m12-jobs-credentials',
     find_program('m12-jobs-credentials.sh'),
     args: systemd_lite,
     suite: 'black-box',
     timeout: 120)
