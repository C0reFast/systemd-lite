# Shared container runtime selection for the acceptance scripts. Docker is
# preferred (works against the system daemon without extra privileges);
# rootless podman needs --cgroups=disabled etc. because the host systemd
# refuses cgroup delegation to unprivileged callers (crun sd-bus EACCES).
# Usage: source this file, then use "${SL_CTR[@]}" in place of
# `podman run` / `docker run`, and sl_ctr_image for image names.

SL_TEST_BASE_IMAGES=(almalinux:9 almalinux:10 rockylinux:9 rockylinux:10 debian:13)

if [[ -n "${SL_CONTAINER_RUNTIME:-}" ]]; then
        SL_CTR_NAME=$SL_CONTAINER_RUNTIME
elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
        SL_CTR_NAME=docker
elif command -v podman >/dev/null 2>&1; then
        SL_CTR_NAME=podman
else
        echo "no container runtime (docker/podman) available" >&2
        exit 1
fi

if [[ "$SL_CTR_NAME" == podman ]]; then
        SL_CTR=(podman run --cgroups=disabled --cgroup-manager=cgroupfs --events-backend=file)
else
        SL_CTR=(docker run)
fi

# podman wants fully-qualified names; docker accepts both.
sl_ctr_image() {
        local img=$1
        if [[ "$SL_CTR_NAME" == docker ]]; then
                printf '%s\n' "${img#docker.io/library/}"
        else
                case "$img" in
                */*) printf '%s\n' "$img" ;;
                *) printf 'docker.io/library/%s\n' "$img" ;;
                esac
        fi
}
