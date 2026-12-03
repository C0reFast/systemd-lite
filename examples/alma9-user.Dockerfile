# AlmaLinux 9, unprivileged USER: the manager auto-detects user scope.
# Build from the repository root:
#   meson compile -C build
#   docker build -f examples/alma9-user.Dockerfile -t sl-alma9-user .
# Run (writable /run tmpfs lets the distro user dbus-broker start; /run/user
# and /run/systemd need their own tmpfs because the base image dirs are
# root-owned):
#   docker run -d --name sl-alma9-user --tmpfs /run:mode=1777 \
#       --tmpfs /run/user:mode=1777 --tmpfs /run/systemd:mode=1777 sl-alma9-user
#   docker exec -u alice -e XDG_RUNTIME_DIR=/run/user/1000 sl-alma9-user \
#       systemctl --user status
# Without the tmpfs the manager still runs; use the built-in CLI instead:
#   docker exec sl-alma9-user systemd-lite show default.target -p ActiveState
FROM almalinux:9

COPY build/src/systemd-lite /usr/bin/systemd-lite

# dbus-broker refuses to launch with an empty machine-id; bake one in
# (or mount a populated /etc/machine-id at run time).
RUN useradd -m alice && \
    printf '%s\n' 0123456789abcdef0123456789abcdef >/etc/machine-id && \
    chmod 0444 /etc/machine-id

USER alice
ENV HOME=/home/alice
ENTRYPOINT ["/usr/bin/systemd-lite"]
