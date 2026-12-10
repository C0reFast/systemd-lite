# Add tools used by the acceptance scripts to an example's runtime stage.
ARG BASE_IMAGE=almalinux:10
FROM ${BASE_IMAGE}
RUN if command -v apt-get >/dev/null; then \
        apt-get update && \
        apt-get install -y --no-install-recommends binutils procps python3 python3-dbus && \
        rm -rf /var/lib/apt/lists/*; \
    else \
        dnf install -y binutils procps-ng python3 python3-dbus && dnf clean all; \
    fi
