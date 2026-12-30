#!/usr/bin/env bash
# Builds the firmware in the esp-matter Docker container. Never touches the
# device: no flashing, no monitoring, no serial port.
set -euo pipefail

# Pinned so builds are repeatable (esp-matter main of 2026-06, ESP-IDF v5.5.4).
IMAGE="espressif/esp-matter@sha256:5809f5200c722e4ee99bf4e3bbc0b606a1bf4ba107246e2a6aacb5f03f2147e6"
BUMP=0
PACK=0
CLEAN=1
DEFAULTS="sdkconfig.defaults"

usage() {
    cat <<USAGE
Usage: $(basename "$0") [--bump] [--pack] [--no-clean] [--simulate]

  --bump      Bump the firmware version first (tools/version.py bump)
  --pack      Wrap the build into a .ota afterwards (tools/version.py pack)
  --no-clean  Keep build/ and sdkconfig (default: clean build)
  --simulate  Build with a simulated water level (needs a clean build)
USAGE
    exit "${1:-1}"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --bump) BUMP=1 ;;
        --pack) PACK=1 ;;
        --no-clean) CLEAN=0 ;;
        --simulate) DEFAULTS="sdkconfig.defaults;sdkconfig.simulate" ;;
        -h|--help) usage 0 ;;
        *) echo "Unknown option: $1" >&2; usage ;;
    esac
    shift
done

if [ "$CLEAN" -eq 0 ] && [ "$DEFAULTS" != "sdkconfig.defaults" ]; then
    echo "--simulate only takes effect in a clean build; drop --no-clean" >&2
    exit 1
fi

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_DIR"

DOCKER=(docker)
if ! docker info >/dev/null 2>&1; then
    systemctl is-active --quiet docker || sudo systemctl start docker
    DOCKER=(sudo docker)
fi

[ "$BUMP" -eq 0 ] || python3 tools/version.py bump
python3 tools/version.py show

CMD="idf.py build"
[ "$CLEAN" -eq 0 ] || CMD="rm -rf build sdkconfig && idf.py -D 'SDKCONFIG_DEFAULTS=$DEFAULTS' set-target esp32h2 && $CMD"
[ "$PACK" -eq 0 ] || CMD="$CMD && python3 tools/version.py pack"

# The image's entrypoint changes directory, hence the explicit cd. The container
# runs as root; hand the output back to the calling user.
"${DOCKER[@]}" run --rm -v "$REPO_DIR":/workspace -w /workspace "$IMAGE" bash -c \
    "trap 'chown -R $(id -u):$(id -g) /workspace' EXIT; cd /workspace && $CMD"

python3 tools/version.py show
