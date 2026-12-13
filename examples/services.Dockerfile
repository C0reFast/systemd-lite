# Build from the repository root after ninja -C build.
FROM debian:13
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    systemd dbus dbus-broker nginx apache2 redis-server postgresql mariadb-server cron curl && \
    rm -rf /var/lib/apt/lists/*

# Restrict startup to the packaged units used by this example.
RUN set -eu; \
    mkdir -p /etc/systemd-lite/units/apache2.service.d /run/dbus; \
    cd /etc/systemd-lite/units; \
    for unit in dbus.socket dbus-broker.service nginx.service apache2.service redis-server.service postgresql@.service mariadb.service cron.service; do \
        cp -L "/usr/lib/systemd/system/$unit" .; \
    done; \
    ln -s dbus-broker.service dbus.service; \
    printf '%s\n' '[Service]' 'PIDFile=/run/apache2/apache2.pid' >apache2.service.d/pid.conf; \
    sed -i 's/^Listen 80$/Listen 8080/' /etc/apache2/ports.conf; \
    sed -i 's/\*:80>/*:8080>/' /etc/apache2/sites-available/000-default.conf; \
    truncate -s 0 /etc/machine-id
COPY examples/services/multi-user.target /etc/systemd-lite/units/
COPY examples/services/check-services /usr/local/bin/
COPY build/src/systemd-lite /usr/bin/systemd-lite
EXPOSE 80 8080
HEALTHCHECK --interval=15s --timeout=10s --start-period=30s CMD ["/usr/local/bin/check-services"]
ENTRYPOINT ["/usr/bin/systemd-lite", "--unit-path=/etc/systemd-lite/units"]
