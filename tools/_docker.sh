# Shared container plumbing. Sourced by idf.sh, flash.sh, monitor.sh and mfg.sh.
#
# Pinned deliberately: `latest` tracks esp-matter main and would move under us.
# release-v1.6 == esp-matter 1.6 + ESP-IDF v5.5.5, published natively for arm64.
IMAGE="espressif/esp-matter:release-v1.6"
CCACHE_VOLUME="matter-co2-ccache"

# Run a command in the toolchain container.
#
# The image's entrypoint sources both export.sh scripts but leaves the shell in
# $ESP_MATTER_PATH, so it discards the working directory — hence the explicit cd.
#
# If $SERIAL_PORT is set, it is passed through with --device. Only the port
# actually in use is exposed, rather than bind-mounting /dev or running privileged.
# See tools/_port.sh for how that path is resolved.
# Containers must never outlive the script that started them. Killing the docker
# client only detaches, so without this an interrupted run leaves a container alive
# holding the serial port, which then blocks the next flash.
_CONTAINER_NAME=""
_cleanup_container() {
    if [ -n "$_CONTAINER_NAME" ]; then
        docker rm -f "$_CONTAINER_NAME" >/dev/null 2>&1 || true
        _CONTAINER_NAME=""
    fi
}

_container_args() {
    _CONTAINER_NAME="matter-co2-$$-${RANDOM}"
    trap _cleanup_container EXIT INT TERM HUP

    # --init runs tini as PID 1, so the payload gets normal signal semantics
    # (PID 1 ignores signals it has no handler for) and orphans get reaped.
    printf '%s\n' --rm --init --name "$_CONTAINER_NAME" \
        -v "$PWD:/project" -v "$CCACHE_VOLUME:/root/.cache" -w /project
    if [ -n "${SERIAL_PORT:-}" ]; then
        printf '%s\n' --device "$SERIAL_PORT:$SERIAL_PORT"
    fi
}

run_in_container() {
    local docker_args=()
    mapfile -t docker_args < <(_container_args)

    if [ -t 0 ] && [ -t 1 ]; then
        docker_args+=(-it)
    fi

    docker run "${docker_args[@]}" "$IMAGE" \
        bash -c 'cd /project && exec "$@"' -- "$@"
}

# Interactive serial monitor.
#
# Deliberately does NOT allocate a docker TTY. With -t the local terminal is put in
# raw mode, so Ctrl+C never becomes a signal: it is sent to the container as a byte,
# and idf_monitor forwards it to the ESP32 rather than exiting (its own exit key is
# Ctrl+]). Without -t the terminal stays in cooked mode, Ctrl+C raises SIGINT, and
# docker's signal proxying passes it to the container, which exits.
#
# idf_monitor still refuses to start without a TTY on its own stdin, so give it one
# inside the container via pty.spawn().
run_monitor_in_container() {
    local docker_args=()
    mapfile -t docker_args < <(_container_args)
    docker_args+=(-i --sig-proxy=true)

    docker run "${docker_args[@]}" "$IMAGE" bash -c '
        cd /project
        exec python3 -c "
import os, pty, sys
sys.exit(os.waitstatus_to_exitcode(pty.spawn(sys.argv[1:])))
" "$@"' -- "$@"
}
