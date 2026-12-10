# Debian 13 (trixie). Build from the repository root.
ARG BASE_IMAGE=debian:13
FROM ${BASE_IMAGE} AS runtime
RUN apt-get update && \
    apt-get install -y --no-install-recommends systemd dbus dbus-broker dbus-user-session && \
    rm -rf /var/lib/apt/lists/* && \
    mkdir -p /etc/systemd/user/sockets.target.wants && \
    ln -sf /usr/lib/systemd/user/dbus.socket \
           /etc/systemd/user/sockets.target.wants/dbus.socket

FROM runtime AS system
COPY build/src/systemd-lite /usr/bin/systemd-lite
ENTRYPOINT ["/usr/bin/systemd-lite"]

FROM system AS user
RUN useradd -u 1000 -m alice && systemd-machine-id-setup
USER alice
ENV HOME=/home/alice
