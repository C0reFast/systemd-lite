# AlmaLinux 9/10 or Rocky Linux 9/10. Build from the repository root.
ARG BASE_IMAGE=almalinux:10
FROM ${BASE_IMAGE} AS runtime
RUN dnf install -y systemd dbus-broker shadow-utils && dnf clean all

FROM runtime AS system
COPY build/src/systemd-lite /usr/bin/systemd-lite
ENTRYPOINT ["/usr/bin/systemd-lite"]

FROM system AS user
RUN useradd -u 1000 -m alice && systemd-machine-id-setup
USER alice
ENV HOME=/home/alice
