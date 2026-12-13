FROM localhost/systemd-lite-test:debian-13
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    nginx redis-server postgresql mariadb-server apache2 cron && rm -rf /var/lib/apt/lists/*
