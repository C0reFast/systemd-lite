# Debian 12 (bookworm), root PID 1. The base image has no systemd/dbus;
# install them (dbus-broker becomes the dbus.service alias, as on RHEL).
# Build from the repository root:
#   meson compile -C build
#   docker build -f examples/debian12.Dockerfile -t sl-debian12 .
# Run:
#   docker run -d --name sl-debian12 sl-debian12
#   docker exec sl-debian12 systemctl status
#   docker exec sl-debian12 busctl list
FROM debian:12

RUN apt-get update && \
    apt-get install -y --no-install-recommends systemd dbus dbus-broker && \
    rm -rf /var/lib/apt/lists/*

COPY build/src/systemd-lite /usr/bin/systemd-lite

ENTRYPOINT ["/usr/bin/systemd-lite"]
