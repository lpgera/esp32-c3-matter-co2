#!/usr/bin/env bash
# Run any command inside the esp-matter container with the IDF/Matter env sourced.
#
#   ./tools/idf.sh idf.py build
#   ./tools/idf.sh idf.py menuconfig
#   ./tools/idf.sh bash              # interactive shell
#
# If a board is plugged in, its serial port is passed through automatically, so
# port-using commands work here too:
#
#   ./tools/idf.sh idf.py flash monitor
set -euo pipefail
cd "$(dirname "$0")/.."
source tools/_docker.sh
source tools/_port.sh

# Best-effort: attach the port if one is present, but never block a plain build
# just because no board is connected.
SERIAL_PORT="$(detect_container_port "" 2>/dev/null || true)"
export SERIAL_PORT

run_in_container "$@"
