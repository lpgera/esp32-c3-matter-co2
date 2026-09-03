# Serial port detection. Sourced by flash.sh, monitor.sh, idf.sh and mfg.sh.
#
# Under OrbStack a board reaches the container one of two ways:
#
#   Forwarded (automatic)
#     USB-to-UART bridges (CP2102, FT232R, PL2303, ...) appear inside the Linux VM
#     under their exact macOS names (/dev/cu.usbserial-XXXX) and stay usable from
#     macOS at the same time. Flashing works, because esptool resets those chips by
#     toggling DTR/RTS on the character device.
#
#   Attached (orb usb attach)
#     The whole USB device moves to Linux and appears as /dev/ttyACM* or
#     /dev/ttyUSB*. This is REQUIRED for boards that use an ESP32's native USB
#     Serial/JTAG peripheral: esptool has to read the USB vendor/product ID to pick
#     the right reset sequence, and a forwarded character device does not carry it.
#     Symptom if you get this wrong:
#       "Failed to get PID of a device on ..., using standard reset sequence"
#       followed by "Failed to connect to ESP32-C3: No serial data received".
#     While attached, the port is not available to macOS.

# Espressif's native USB Serial/JTAG peripheral.
ESP_USB_VID_PID="303a:1001"

# Print the OrbStack bus id for the board, e.g. 02100000.
#
# `orb usb attach` accepts either the bus id or vid:pid, but `orb usb detach` only
# takes the bus id -- so commands we print for the user must use this, not the
# vid:pid.
esp_usb_bus_id() {
    orb usb list 2>/dev/null | awk -v vp="$ESP_USB_VID_PID" '$2 == vp { print $1; exit }'
}

# Print "attached", "detached", or nothing if no such device is plugged in.
esp_usb_jtag_state() {
    orb usb list 2>/dev/null \
        | awk -v vp="$ESP_USB_VID_PID" '$0 ~ vp { print ($NF == "attached") ? "attached" : "detached"; exit }'
}

# List serial devices visible inside the Linux VM. Only a directory listing is
# needed, so this does not require --privileged.
_list_vm_ports() {
    docker run --rm -v /dev:/host-dev alpine:latest \
        sh -c 'ls -1 /host-dev/ttyACM* /host-dev/ttyUSB* 2>/dev/null' 2>/dev/null \
        | sed 's|^/host-dev|/dev|'
}

# Serial ports on the macOS side.
_list_host_ports() {
    local dev
    for pattern in '/dev/cu.usbmodem*' '/dev/cu.usbserial-*' '/dev/cu.SLAB_USBtoUART*'; do
        for dev in $pattern; do
            [ -e "$dev" ] && echo "$dev"
        done
    done
}

# Resolve the port to use on the macOS host (for --host flashing).
detect_host_port() {
    local explicit="${1:-}"
    if [ -n "$explicit" ]; then
        if [ ! -e "$explicit" ]; then
            echo "error: serial port '$explicit' does not exist" >&2
            return 1
        fi
        echo "$explicit"
        return 0
    fi

    local candidates
    mapfile -t candidates < <(_list_host_ports)

    if [ ${#candidates[@]} -eq 0 ]; then
        echo "error: no ESP32 serial port found on the host." >&2
        if [ "$(esp_usb_jtag_state)" = "attached" ]; then
            echo >&2
            echo "The board is currently attached to Linux, so macOS cannot see it." >&2
            echo "Return it to macOS with:" >&2
            echo >&2
            echo "    orb usb detach $(esp_usb_bus_id)" >&2
        else
            echo "       Plug the board in, or pass the port explicitly." >&2
        fi
        return 1
    fi

    if [ ${#candidates[@]} -gt 1 ]; then
        echo "note: multiple ports found, using ${candidates[0]}" >&2
    fi
    echo "${candidates[0]}"
}

# Resolve the port to use from inside the container.
detect_container_port() {
    local explicit="${1:-}"
    if [ -n "$explicit" ]; then
        echo "$explicit"
        return 0
    fi

    # Prefer a fully attached device: it is the only mode that works for native
    # USB Serial/JTAG boards, and it is fine for bridges too.
    local vm_ports
    mapfile -t vm_ports < <(_list_vm_ports)
    if [ ${#vm_ports[@]} -gt 0 ]; then
        if [ ${#vm_ports[@]} -gt 1 ]; then
            echo "note: multiple ports in the Linux VM, using ${vm_ports[0]}" >&2
        fi
        echo "${vm_ports[0]}"
        return 0
    fi

    # Otherwise use whatever OrbStack forwards automatically. Reading the port this
    # way works fine; only flashing needs more (see require_flashable_port).
    local host_ports
    mapfile -t host_ports < <(_list_host_ports)
    if [ ${#host_ports[@]} -gt 0 ]; then
        echo "${host_ports[0]}"
        return 0
    fi

    echo "error: no ESP32 serial port found, on the host or in the Linux VM." >&2
    echo "       Plug the board in, or pass the port explicitly." >&2
    return 1
}

# Flashing needs more than a readable character device.
#
# esptool has to identify the chip over USB to choose a reset sequence. A forwarded
# serial device does not carry the USB vendor/product ID, so for a board using an
# ESP32's native USB Serial/JTAG peripheral esptool falls back to DTR/RTS and fails.
# Bridge chips (CP2102, FT232R) are fine either way, since DTR/RTS is how they reset.
#
# The macOS name is the reliable signal: native USB enumerates as cu.usbmodem*, while
# bridges appear as cu.usbserial-* or cu.SLAB_USBtoUART*. `orb usb list` is not
# reliable here -- it can still report "attached" after the board has re-enumerated
# and left the VM.
require_flashable_port() {
    local port="$1"

    # A device node inside the VM means a real USB passthrough; nothing more to check.
    case "$port" in
        /dev/ttyACM*|/dev/ttyUSB*) return 0 ;;
    esac

    # Forwarded bridge chips reset fine over DTR/RTS.
    case "$port" in
        /dev/cu.usbmodem*) ;;
        *) return 0 ;;
    esac

    echo "error: $port is a forwarded serial device for a board using the ESP32's" >&2
    echo "       native USB Serial/JTAG peripheral. esptool cannot reset it that way" >&2
    echo "       and will fail with \"No serial data received\"." >&2
    echo >&2
    local bus_id
    bus_id="$(esp_usb_bus_id)"
    : "${bus_id:=<bus-id from \'orb usb list\'>}"

    echo "       Attach the whole USB device to Linux first:" >&2
    echo >&2
    echo "           orb usb attach $bus_id" >&2
    echo >&2
    echo "       It then appears as /dev/ttyACM0 and is taken away from macOS until" >&2
    echo "       you run 'orb usb detach $bus_id'. If it is already listed as attached" >&2
    echo "       but flashing still fails, detach and re-attach: the state goes stale" >&2
    echo "       when the board re-enumerates after a reset." >&2
    echo >&2
    echo "       To flash from macOS instead, use: $(basename "$0") --host" >&2
    return 1
}
