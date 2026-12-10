#!/usr/bin/env bash
# Run each supplied image's real systemctl/busctl against the static binary.
set -euo pipefail
source "$(dirname "$0")/container-lib.sh"

binary=$(realpath "${1:?}")
shift
fails=0
images=("$@")
if (( $# == 0 )); then
    for base in "${SL_TEST_BASE_IMAGES[@]}"; do
        if fixture=$(bash "$(dirname "$0")/prepare-container-image.sh" "$base"); then
            images+=("$fixture")
        else
            fails=1
        fi
    done
fi

for image in "${images[@]}"; do
    image=$(sl_ctr_image "$image")
    echo "=== $image ==="
    "${SL_CTR[@]}" --rm --pull=never -v "$binary:/sl:ro" "$image" bash -euo pipefail -c '
        systemctl --version | head -1
        # Boot our own target; distro units are left untouched.
        printf "[Unit]\nWants=demo.service\n" >/etc/systemd/system/matrix.target
        ln -sf matrix.target /etc/systemd/system/default.target
        printf "%s\n" "[Unit]" "Description=matrix demo" "DefaultDependencies=no" \
            "[Service]" "Type=oneshot" "RemainAfterExit=yes" \
            "ExecStart=/bin/sh -c \"printf started >/tmp/started\"" \
            "ExecStop=/bin/sh -c \"printf stopped >/tmp/stopped\"" \
            >/etc/systemd/system/demo.service
        /sl --test-mode --unit-path=/etc/systemd/system >/tmp/daemon.log 2>&1 &
        daemon=$!
        for _ in $(seq 1 100); do [[ -S /run/systemd/private ]] && break; sleep 0.1; done
        test -S /run/systemd/private
        test -d /run/systemd/system   # sd_booted() for the client
        sc() { systemctl --no-pager --no-ask-password "$@"; }
        for _ in $(seq 1 100); do [[ -f /tmp/started ]] && break; sleep 0.1; done
        test -f /tmp/started
        sc status demo.service | grep -q "matrix demo"
        sc show demo.service -p ActiveState -p SubState | grep -q "ActiveState=active"
        sc show demo.service -p FragmentPath | grep -q /etc/systemd/system/demo.service
        sc stop demo.service
        test -f /tmp/stopped
        sc show demo.service -p ActiveState | grep -q "ActiveState=inactive"
        rm -f /tmp/started
        sc start demo.service
        test -f /tmp/started
        sc restart demo.service
        sc show demo.service -p ActiveState | grep -q "ActiveState=active"
        sc list-units --all | grep demo.service >/dev/null
        sc list-units "demo.*" | grep demo.service >/dev/null
        sc list-unit-files | grep demo.service >/dev/null
        sc daemon-reload
        if sc status nonexistent.service >/dev/null 2>&1; then exit 1; fi
        sc show nonexistent.service -p LoadState | grep -q "LoadState=not-found"
        bc() { busctl --address=unix:path=/run/systemd/private "$@"; }
        bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
            org.freedesktop.systemd1.Manager GetUnit s demo.service | grep -q demo_2eservice
        bc call org.freedesktop.systemd1 /org/freedesktop/systemd1/unit/demo_2eservice \
            org.freedesktop.DBus.Properties GetAll s "" | grep "\"ExecStart\"" >/dev/null
        if bc call org.freedesktop.systemd1 /org/freedesktop/systemd1 \
            org.freedesktop.systemd1.Manager Dump >/dev/null 2>/tmp/dump.err; then exit 1; fi
        grep -q "Unknown method Dump" /tmp/dump.err
        kill "$daemon"; wait "$daemon" || true
        echo "matrix OK: $(systemctl --version | head -1)"
    ' 2>&1 | grep -v 'level=warning' || fails=1
done
exit "$fails"
