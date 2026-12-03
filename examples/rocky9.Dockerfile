# Rocky Linux 9, root PID 1. The minimal rockylinux:9 image ships neither
# systemd nor a bus, so install the client tools and dbus-broker first.
# Build from the repository root:
#   meson compile -C build
#   docker build -f examples/rocky9.Dockerfile -t sl-rocky9 .
# Run:
#   docker run -d --name sl-rocky9 sl-rocky9
#   docker exec sl-rocky9 systemctl status
FROM rockylinux:9

RUN dnf install -y -q systemd dbus-broker && dnf clean all

COPY build/src/systemd-lite /usr/bin/systemd-lite

ENTRYPOINT ["/usr/bin/systemd-lite"]
