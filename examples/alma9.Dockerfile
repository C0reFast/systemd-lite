# AlmaLinux 9, root PID 1: system scope with the distro dbus-broker.
# Build from the repository root:
#   meson compile -C build
#   docker build -f examples/alma9.Dockerfile -t sl-alma9 .
# Run:
#   docker run -d --name sl-alma9 sl-alma9
#   docker exec sl-alma9 systemctl status
#   docker exec sl-alma9 systemctl enable --now nginx   # after dnf install nginx
FROM almalinux:9

COPY build/src/systemd-lite /usr/bin/systemd-lite

# The manager initializes an empty /etc/machine-id at boot and socket-
# activates the distro dbus.socket / dbus.service pair; nothing else needed.
ENTRYPOINT ["/usr/bin/systemd-lite"]
