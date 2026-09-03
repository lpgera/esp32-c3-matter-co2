#!/usr/bin/env bash
#
# Per-device Matter credentials.
#
# This is the capability the old PlatformIO/Arduino build could not provide: the
# Arduino Matter wrapper bakes one hard-coded test passcode into every binary, so
# two units built from the same source share a pairing code and cannot both be
# commissioned. esp-matter-mfg-tool instead generates a distinct factory partition
# per device — its own DAC, passcode, discriminator and QR code — which is flashed
# to the `fctry` partition alongside the shared application image.
#
# Usage:
#   ./tools/mfg.sh generate [count]        # default 5 devices, output under mfg/
#   ./tools/mfg.sh list                    # show generated devices and their codes
#   ./tools/mfg.sh flash <uuid> [port]     # flash one device's factory partition
#                                          # (add --host to flash from the host)
#
# NOTE: mfg/ contains DAC private keys. It is gitignored and must stay that way.

set -euo pipefail
cd "$(dirname "$0")/.."
source tools/_docker.sh

# `fctry` offset from partitions.csv. Keep the two in sync.
FCTRY_OFFSET="0x3E0000"

# Test vendor/product IDs. The certification declaration passed to the tool must
# match these exactly, which is why Chip-Test-CD-FFF2-8001.der is used below.
VENDOR_ID="0xFFF2"
PRODUCT_ID="0x8001"
VENDOR_NAME="Gera"
PRODUCT_NAME="S8 CO2 Sensor"
HW_VERSION="1"
HW_VERSION_STR="v1.0"

usage() {
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
}

cmd_generate() {
    local count="${1:-5}"
    local mfg_date
    mfg_date="$(date +%Y%m%d)"

    echo "Generating $count device identities (VID $VENDOR_ID / PID $PRODUCT_ID)..."

    # esp-matter-mfg-tool is not baked into the image, but everything it depends on
    # is: chip-cert lives at /usr/local/bin and the CHIP test certificates ship with
    # the vendored connectedhomeip tree.
    #
    # The --pai arguments matter. Without a PAI (or PAA) the tool silently emits
    # commissioning data only -- no DAC, no DAC private key -- and the device then
    # fails attestation during commissioning. Signing with the CHIP test PAI gives
    # each unit its own DAC chaining up to the well-known CHIP test PAA, which
    # commissioners can be configured to trust (see README).
    run_in_container bash -lc "
        set -euo pipefail
        python3 -m pip install --quiet --disable-pip-version-check esp-matter-mfg-tool
        CREDS=\$ESP_MATTER_PATH/connectedhomeip/connectedhomeip/credentials/test
        CD=\$CREDS/certification-declaration/Chip-Test-CD-FFF2-8001.der
        PAI_CERT=\$CREDS/attestation/Chip-Test-PAI-FFF2-NoPID-Cert.pem
        PAI_KEY=\$CREDS/attestation/Chip-Test-PAI-FFF2-NoPID-Key.pem
        for f in \"\$CD\" \"\$PAI_CERT\" \"\$PAI_KEY\"; do
            test -f \"\$f\" || { echo \"error: expected test credential not found: \$f\" >&2; exit 1; }
        done
        esp-matter-mfg-tool -n $count \
            -cd \"\$CD\" \
            --pai -c \"\$PAI_CERT\" -k \"\$PAI_KEY\" \
            -v $VENDOR_ID --vendor-name '$VENDOR_NAME' \
            -p $PRODUCT_ID --product-name '$PRODUCT_NAME' \
            --hw-ver $HW_VERSION --hw-ver-str $HW_VERSION_STR \
            --mfg-date $mfg_date \
            --outdir /project/mfg
    "

    echo
    cmd_list
}

cmd_list() {
    if [ ! -d mfg ]; then
        echo "No credentials generated yet. Run: ./tools/mfg.sh generate" >&2
        exit 1
    fi
    echo "Generated devices:"
    echo
    local found=0
    while IFS= read -r csv; do
        found=1
        local uuid
        uuid="$(basename "$(dirname "$csv")")"
        echo "  $uuid"
        # Header row then the values; print them as label: value pairs.
        paste -d'\n' \
            <(head -1 "$csv" | tr ',' '\n') \
            <(sed -n '2p' "$csv" | tr ',' '\n') \
            | paste -d' ' - - | sed 's/^/    /'
        echo
    done < <(find mfg -name '*-onb_codes.csv' | sort)

    if [ "$found" -eq 0 ]; then
        echo "  (none found under mfg/)" >&2
        exit 1
    fi
}

cmd_flash() {
    local use_host=0
    local args=()
    for a in "$@"; do
        case "$a" in
            --host) use_host=1 ;;
            *)      args+=("$a") ;;
        esac
    done

    local uuid="${args[0]:-}"
    [ -n "$uuid" ] || usage

    # Resolve the device before touching the serial port, so a typo in the uuid
    # is reported even with no board plugged in.
    local bin
    bin="$(find mfg -path "*${uuid}*" -name '*-partition.bin' 2>/dev/null | head -1)"
    if [ -z "$bin" ]; then
        echo "error: no factory partition found for '$uuid'" >&2
        echo "       run './tools/mfg.sh list' to see what is available" >&2
        exit 1
    fi

    source tools/_port.sh
    local port

    if [ "$use_host" -eq 0 ]; then
        port="$(detect_container_port "${args[1]:-}")"
        require_flashable_port "$port"
        echo "Flashing $bin to $FCTRY_OFFSET on $port"
        # esptool inside the image is v4, which still uses the underscore spelling.
        SERIAL_PORT="$port" run_in_container \
            esptool.py --chip esp32c3 --port "$port" --baud "${ESPTOOL_BAUD:-460800}" \
            write_flash "$FCTRY_OFFSET" "/project/$bin"
        return $?
    fi

    port="$(detect_host_port "${args[1]:-}")"
    echo "Flashing $bin to $FCTRY_OFFSET on $port"
    # Host fallback uses Homebrew esptool v5, which needs the dashed spelling.
    set -x
    esptool --chip esp32c3 --port "$port" --baud "${ESPTOOL_BAUD:-460800}" \
        write-flash "$FCTRY_OFFSET" "$bin"
}

case "${1:-}" in
    generate) shift; cmd_generate "$@" ;;
    list)     shift; cmd_list "$@" ;;
    flash)    shift; cmd_flash "$@" ;;
    *)        usage ;;
esac
