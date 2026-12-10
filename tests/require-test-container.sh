# Source this before a test starts services or writes system paths.
if [[ "${SL_TEST_CONTAINER:-}" != 1 ]] ||
   [[ ! -f /.dockerenv && ! -f /run/.containerenv ]]; then
    echo "Run tests via meson test or tests/container-test.sh." >&2
    exit 1
fi
