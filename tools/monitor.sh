#!/usr/bin/env bash
# Serial monitor, via idf.py inside the container.
#
#   ./tools/monitor.sh
#   ./tools/monitor.sh /dev/cu.usbmodem1101
#
# Unlike a raw `screen` session this decodes panic backtraces against the ELF,
# which matters on a C3 where a Matter app is close to its RAM limits.
# Quit with Ctrl-C.
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/_docker.sh
source tools/_port.sh

# idf_monitor is interactive and refuses to run without a terminal. Catch that
# here rather than letting it fail several layers down with a cryptic message.
if [ ! -t 0 ] || [ ! -t 1 ]; then
    echo "error: monitor needs a terminal (stdin/stdout are not a TTY)." >&2
    echo "       To capture output to a file instead, use:" >&2
    echo "         ./tools/idf.sh idf.py -p <port> monitor | tee log.txt   # from a terminal" >&2
    exit 1
fi

PORT="$(detect_container_port "${1:-}")"

echo "Monitoring $PORT. Quit with Ctrl-C."
SERIAL_PORT="$PORT" run_monitor_in_container idf.py -p "$PORT" monitor
