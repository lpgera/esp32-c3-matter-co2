#!/usr/bin/env bash
# Flash the application.
#
#   ./tools/flash.sh                       # auto-detect the port
#   ./tools/flash.sh /dev/cu.usbmodem1101  # explicit port
#   ./tools/flash.sh --host                # flash from the host instead
#
# By default this runs idf.py inside the container, with the serial port passed
# through by OrbStack. --host falls back to the host's own esptool, for when the
# device is not forwarded into the VM (or on a Docker runtime without USB support).
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/_docker.sh
source tools/_port.sh

USE_HOST=0
ARGS=()
for arg in "$@"; do
    case "$arg" in
        --host) USE_HOST=1 ;;
        *)      ARGS+=("$arg") ;;
    esac
done

if [ "$USE_HOST" -eq 0 ]; then
    PORT="$(detect_container_port "${ARGS[0]:-}")"
    require_flashable_port "$PORT"
    echo "Flashing application via the container on $PORT"
    SERIAL_PORT="$PORT" run_in_container idf.py -p "$PORT" flash
    exit $?
fi

PORT="$(detect_host_port "${ARGS[0]:-}")"

# ---- Host fallback -------------------------------------------------------
# Reads build/flash_project_args so offsets never drift from partitions.csv.
BUILD_DIR="build"
ARGS_FILE="$BUILD_DIR/flash_project_args"

if [ ! -f "$ARGS_FILE" ]; then
    echo "error: $ARGS_FILE not found — run './tools/idf.sh idf.py build' first" >&2
    exit 1
fi

BAUD="${ESPTOOL_BAUD:-460800}"

# esptool v5 (Homebrew) renamed the flash options to dashed form, but ESP-IDF
# still emits the underscore spellings. Translate as we go, and make the image
# paths relative to the build directory.
mapfile -t RAW < <(tr ' ' '\n' < "$ARGS_FILE" | grep -v '^$')

ESPTOOL_ARGS=()
i=0
while [ $i -lt ${#RAW[@]} ]; do
    tok="${RAW[$i]}"
    case "$tok" in
        --flash_mode) ESPTOOL_ARGS+=("--flash-mode" "${RAW[$((i+1))]}"); i=$((i+2)) ;;
        --flash_freq) ESPTOOL_ARGS+=("--flash-freq" "${RAW[$((i+1))]}"); i=$((i+2)) ;;
        --flash_size) ESPTOOL_ARGS+=("--flash-size" "${RAW[$((i+1))]}"); i=$((i+2)) ;;
        *.bin)        ESPTOOL_ARGS+=("$BUILD_DIR/$tok"); i=$((i+1)) ;;
        *)            ESPTOOL_ARGS+=("$tok"); i=$((i+1)) ;;
    esac
done

echo "Flashing from host to $PORT at $BAUD baud"
set -x
exec esptool --chip esp32c3 --port "$PORT" --baud "$BAUD" write-flash "${ESPTOOL_ARGS[@]}"
