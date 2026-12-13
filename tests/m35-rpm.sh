#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
mkdir -p /run/dbus /run/httpd /run/nginx
for unit in nginx.service httpd.service dbus.socket dbus-broker.service; do
    cp -L "/usr/lib/systemd/system/$unit" .
done
ln -s dbus-broker.service dbus.service
printf '%s\n' '[Unit]' Wants=dbus.socket >multi-user.target
sed -i 's/^Listen 80$/Listen 8080/' /etc/httpd/conf/httpd.conf
echo rpm-httpd >/var/www/html/index.html
echo rpm-nginx >/usr/share/nginx/html/index.html
boot
probe() {
    python3 - <<'PY'
import http.client
for port, body in [(80, b'rpm-nginx'), (8080, b'rpm-httpd')]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    c.request("GET", "/")
    assert c.getresponse().read().strip() == body
PY
    busctl --system list | grep -F org.freedesktop.systemd1 >/dev/null
}
sc start nginx httpd
probe
nginx=$(sc show nginx -p MainPID --value)
sc reload nginx httpd
probe
sc restart httpd
probe
sc stop httpd
[[ $(sc show nginx -p MainPID --value) == "$nginx" ]]
sc stop nginx
idle
