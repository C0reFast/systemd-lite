# Debian 12 (bookworm), unprivileged USER. The user bus socket unit lives in
# dbus-user-session, and Debian's user presets do not enable it (RHEL-family
# images do), so install that package and wire the wants symlink manually.
# Build from the repository root:
#   meson compile -C build
#   docker build -f examples/debian12-user.Dockerfile -t sl-debian12-user .
# Run (writable /run tmpfs lets the distro user dbus-broker start; /run/user
# and /run/systemd need their own tmpfs because the base image dirs are
# root-owned):
#   docker run -d --name sl-debian12-user --tmpfs /run:mode=1777 \
#       --tmpfs /run/user:mode=1777 --tmpfs /run/systemd:mode=1777 sl-debian12-user
#   docker exec -u alice -e XDG_RUNTIME_DIR=/run/user/1000 sl-debian12-user \
#       systemctl --user status
FROM debian:12

RUN apt-get update && \
    apt-get install -y --no-install-recommends systemd dbus dbus-broker dbus-user-session && \
    rm -rf /var/lib/apt/lists/* && \
    useradd -m alice && \
    mkdir -p /etc/systemd/user/sockets.target.wants && \
    ln -s /usr/lib/systemd/user/dbus.socket \
          /etc/systemd/user/sockets.target.wants/dbus.socket

COPY build/src/systemd-lite /usr/bin/systemd-lite

USER alice
ENV HOME=/home/alice
ENTRYPOINT ["/usr/bin/systemd-lite"]
