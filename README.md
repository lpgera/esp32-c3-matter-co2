# Matter CO2 sensor

A Matter Air Quality Sensor built from an ESP32-C3 and a Senseair S8 CO2 module.
Built with ESP-IDF and [esp-matter](https://github.com/espressif/esp-matter), entirely
inside Docker — nothing is installed on the host except Docker and `esptool`.

The device appears on a Matter fabric as an **Air Quality Sensor** on endpoint 1, with:

- `CarbonDioxideConcentrationMeasurement` — the CO2 reading in ppm
- `AirQuality` — a Good/Fair/Moderate/Poor/VeryPoor/ExtremelyPoor band derived from it

Each unit is flashed with its **own factory partition**, so every board has a unique
Device Attestation Certificate, passcode, discriminator and pairing code.

It also serves a small [web interface](#web-interface) on the local network for
status, calibration and ABC control — the things a Matter controller does not expose.

## Components

- ESP32-C3 (DevKitM-1 or similar, 4 MB flash)
- Senseair S8 CO2 sensor

## Wiring

| Senseair S8 Pin | ESP32-C3 Pin | Notes |
| :--- | :--- | :--- |
| **G0** | **GND** | Common ground |
| **G+** | **5V / VBUS** | Requires 4.5 – 5.25 V. Do NOT use 3.3V to power the sensor. |
| **TXD** | **GPIO 1** (ESP RX) | Sensor's transmit line into the ESP |
| **RXD** | **GPIO 0** (ESP TX) | ESP's transmit line into the sensor |

The pins are configurable — `idf.py menuconfig` → *Matter CO2 Sensor* → *Senseair S8 sensor*.

The ESP32-C3 die temperature is logged on every polling cycle alongside the CO2
reading, so the two always describe the same moment. Note it is the chip temperature,
not ambient — it runs well above room temperature because the CPU and Wi-Fi radio heat
the package, which is why it is logged rather than published as a Matter temperature
sensor.

The onboard LED (GPIO 8) reports state:

| LED | Meaning |
| :--- | :--- |
| **Blinking** (1 Hz) | Not commissioned — waiting to be added to a fabric |
| **On** | Commissioned, joining the network |
| **Off** | Commissioned and on the network — the normal resting state |

Each transition is also logged, e.g. `Status LED: off (on network)`, so the state is
visible over serial as well.

The BOOT button (GPIO 9) does one thing: **hold it 5 seconds** for a factory reset.
That clears the fabric and the stored Wi-Fi credentials, but *not* the `fctry`
partition, so the device keeps its DAC and pairing code and can be re-commissioned
with the same QR.

## Prerequisites

- [OrbStack](https://orbstack.dev) (the `espressif/esp-matter` image is published
  natively for arm64, so there is no emulation penalty)
- Optionally `esptool` on the host (`brew install esptool`), only for `--host` flashing

OrbStack reaches the board one of two ways, and which one you need depends on the
board. The scripts detect this and pass just the one device through with `--device`,
so build, flash and monitor all run in the container.

**USB-to-UART bridge boards** (CP2102, FT232R, ...) are forwarded automatically. They
appear inside the Linux VM under their exact macOS names — `/dev/cu.usbserial-XXXX` is
the same path on both sides — and stay usable from macOS at the same time.

**Native USB Serial/JTAG boards** (this one: an ESP32-C3 exposing its built-in USB
peripheral, `303a:1001`) must be attached explicitly:

```bash
orb usb list                 # find the bus id, e.g. 02100000
orb usb attach 02100000      # appears in the VM as /dev/ttyACM0
orb usb detach 02100000      # give it back to macOS
```

`attach` accepts either the bus id or `vid:pid`, but **`detach` only takes the bus
id**. Two quirks worth knowing:

- `orb usb list` can keep reporting `attached` after the board has re-enumerated and
  left the VM. If flashing fails while it claims to be attached, detach and re-attach.
- After a detach, macOS may not re-enumerate the board on its own. If no
  `/dev/cu.usbmodem*` appears, unplug and replug it.

Forwarding alone is not enough here. The forwarded character device does not carry the
USB vendor/product ID, so esptool cannot tell it is talking to a USB-Serial/JTAG chip,
falls back to the DTR/RTS reset sequence, and fails with:

```
Failed to get PID of a device on /dev/cu.usbmodemXXXX, using standard reset sequence
A fatal error occurred: Failed to connect to ESP32-C3: No serial data received
```

The scripts detect this case and tell you to attach. While attached, the port is not
available to macOS.

> This is OrbStack-specific. Docker Desktop cannot pass USB serial through on macOS —
> there, use the `--host` flag described under [Flash](#flash).

## Build

```bash
./tools/idf.sh idf.py set-target esp32c3   # once
./tools/idf.sh idf.py build
```

`tools/idf.sh` runs any command inside the toolchain container. `./tools/idf.sh bash`
gives you a shell with the ESP-IDF and esp-matter environments already sourced, and
`./tools/idf.sh idf.py menuconfig` works as usual. If a board is plugged in its port is
attached automatically, so `./tools/idf.sh idf.py flash monitor` works directly.

The first `docker pull` fetches ~5.7 GB, and a cold Matter build takes a while.
Incremental rebuilds are fast (ccache persists in a named volume).

## Generate per-device credentials

This is the step the earlier Arduino-based build could not do: the Arduino Matter
wrapper bakes a single hard-coded test passcode into every binary, so two boards
flashed from the same source share a pairing code and cannot both be commissioned.

```bash
./tools/mfg.sh generate 5     # five distinct device identities
./tools/mfg.sh list           # show their pairing codes
```

Each device gets its own directory under `mfg/` containing:

- `<uuid>-partition.bin` — factory NVS image: discriminator, SPAKE2+ verifier,
  Certification Declaration, PAI, and a **unique DAC + private key**
- `<uuid>-onb_codes.csv` — QR payload, manual pairing code, passcode, discriminator
- `<uuid>-qrcode.png` — scannable during commissioning

> `mfg/` contains DAC **private keys** and is gitignored. Keep it that way.

## Flash

```bash
./tools/flash.sh                                   # application
./tools/mfg.sh flash <uuid>                        # that unit's factory partition
./tools/monitor.sh                                 # serial log (quit: Ctrl-C)
```

All three auto-detect the serial port and accept an explicit one as the first argument.
The application image is shared across units; only the factory partition differs.

`monitor.sh` runs ESP-IDF's own monitor, so panic backtraces are decoded against the
ELF — worth having on a C3, where a Matter app runs close to the RAM limit. It runs
without a docker TTY so that Ctrl-C stays a signal and exits; with `-t` the terminal
is in raw mode and Ctrl-C is passed through to the ESP32 instead, leaving
idf_monitor's own Ctrl-] as the only way out.

Monitoring works over a plain forwarded port; only flashing needs `orb usb attach`.
Note that `orb usb list` can report a device as `attached` after it has re-enumerated
and left the VM — if flashing suddenly fails, detach and re-attach.

If a device is not auto-forwarded into the VM, the scripts say so and point at
`orb usb attach`. Failing that, `./tools/flash.sh --host` and
`./tools/mfg.sh flash <uuid> --host` use the host's own `esptool` instead — note that
this needs the board detached from Linux, so macOS can see it again.

To confirm a unit picked up its own identity, check the discriminator it advertises
against `./tools/mfg.sh list`:

```
chip[DIS]: Advertise commission parameter vendorID=65522 productID=32769 discriminator=3375
```

## Web interface

Once the device is on the network it serves a small control panel on port 80. Find
its address from the serial log or your router.

The page shows the current reading and its air quality band, the ABC period, sensor
firmware and ID, decoded MeterStatus fault flags, uptime, core temperature, free
heap, Wi-Fi SSID and signal strength, both IP addresses and whether the device is
commissioned, and which OTA slot is running. It refreshes every five seconds. From
it, you can set the ABC period, run a manual calibration, upload new firmware, reboot
and factory reset.

The page is a single self-contained document, gzipped at build time and served
straight out of flash — about 4 KB on the wire, no external requests.

> **There is no authentication and no TLS.** Anyone who can reach the device on your
> network can recalibrate it, reboot it, or factory reset it out of its Matter
> fabric. That is a deliberate trade for a LAN-only sensor: HTTPS alongside Matter
> does not fit in an ESP32-C3's RAM, and a password sent over plain HTTP would only
> look like security. Keep the device on a network you trust, or on an IoT VLAN.
>
> **Firmware upload is the exception** — it is gated on the image signature rather
> than on network access, because that endpoint is the one that is not recoverable.
> See [Firmware updates](#firmware-updates).

The same endpoints are usable directly, which is handy for scripting:

```bash
curl -s http://<ip>/api/status
curl -s -X POST http://<ip>/api/abc -H 'Content-Type: application/json' -d '{"hours":0}'
curl -s -X POST http://<ip>/api/calibrate
curl -s -X POST http://<ip>/api/reboot
curl -s -X POST http://<ip>/api/factory-reset
curl -s -X POST http://<ip>/api/firmware \
     -H 'Content-Type: application/octet-stream' --data-binary @build/matter-co2.bin
```

`/api/calibrate` returns `202` immediately and the calibration runs in the
background; poll `/api/status` and watch `calibration.state` go from `running` to
`ok`, `timeout` or `failed`.

The device serves **two connections at a time** — enough for the page, deliberately
not enough to be a general-purpose server. Extra connections are dropped
least-recently-used rather than queued.

## Firmware updates

The partition table is dual-slot (`ota_0` / `ota_1`, 1.875 MB each). An upload is
written to whichever slot is not running, verified, and booted into on the next
restart. The `fctry` partition is untouched, so the device keeps its DAC and pairing
code and rejoins its Matter fabric without re-commissioning.

Upload the image from the page, or:

```bash
curl -s -X POST http://<ip>/api/firmware \
     -H 'Content-Type: application/octet-stream' --data-binary @build/matter-co2.bin
```

### Signing

Images must be signed. This is what stands in for authentication on that endpoint:
recalibrating the sensor is annoying, but replacing its firmware is arbitrary code
execution on your network, and the Wi-Fi credentials are in NVS.

Generate the key once:

```bash
./tools/idf.sh espsecure.py generate_signing_key --version 2 --scheme rsa3072 secure/app_signing_key.pem
```

`secure/` is gitignored, like `mfg/`. **Back this key up.** The build signs
`matter-co2.bin` automatically from then on.

The trust anchor is the *running* firmware's own signature block: `esp_ota_end()`
compares the uploaded image's public-key digest against it and refuses anything
signed with a different key. Three things follow.

- **The first signed build has to go on over USB.** Firmware built before signing was
  enabled carries no signature block, so it has no digest to compare against and will
  refuse every upload. Flash once over serial; after that, updates go over the
  network.
- **Losing the key ends network updates**, but not updates altogether — USB flashing
  still works.
- **The bootloader does not verify signatures**, so an unsigned dev build still boots
  if you flash it over USB. This is not a choice: `SECURE_SIGNED_ON_BOOT_NO_SECURE_BOOT`
  depends on the Secure Boot V1 ECDSA scheme, and the ESP32-C3 is V2/RSA-3072 only.
  It is convenient here — the signing key can never brick a board, and the dev
  workflow is unchanged. It also means signing protects the *network* path
  specifically, which is the threat it is there for.

## Calibration

**Background calibration takes whatever the sensor is reading at that moment and
defines it as 400 ppm.** There are no preconditions enforced in firmware, so it is on
you to have the sensor in settled fresh air first — running it indoors at 1200 ppm
leaves the sensor reading roughly 800 ppm low until it is corrected.

The whole thing takes up to about half a minute. The sensor acknowledges the command
within ~15 s, but its CO2 value lives in a register it only rewrites at the end of a
measurement cycle, so the firmware waits a further 10 s before taking the "after"
reading — otherwise that reading is just the pre-calibration measurement again.

### ABC

Automatic Baseline Calibration is on by default with a 180-hour (7.5 day) period. It
assumes the lowest reading in each window is fresh air and corrects toward that, which
keeps the sensor honest in a room that gets aired out — with no user action at all.

In a space that never reaches ~400 ppm — a continuously occupied bedroom, a small office
— ABC works against you, dragging the calibration off over time. There, set the period 
to 0 to disable it and calibrate manually instead.

The period lives in the sensor's own non-volatile memory and survives power cycles, so
it is only ever written on an explicit request, never applied from config at boot.

## Commissioning

Use the manual pairing code or QR image from `./tools/mfg.sh list`.

The credentials are signed by the **CHIP test PAI**, which chains to the well-known
Matter test PAA (vendor ID `0xFFF2`, product ID `0x8001`). That is the right choice for a
DIY build, but it is worth being clear about what it does and does not get you:

- **Home Assistant** — works. Its Matter server accepts development certificates.
- **Apple Home / Google Home** — these apply stricter attestation checks against the
  Distributed Compliance Ledger, and may warn about an uncertified accessory or refuse
  to pair. A production device needs a real vendor ID from the CSA and a DAC issued
  against it.

Commission with Home Assistant first: it separates firmware problems from attestation
rejections. Switching to production certificates later means changing the arguments at
the top of `tools/mfg.sh` — the pipeline itself does not change.

## Layout

| Path | Purpose |
| :--- | :--- |
| `main/app_main.cpp` | Matter node, air quality endpoint, sensor polling and calibration task |
| `main/s8_uart.c` | Senseair S8 driver (Modbus RTU over UART) |
| `main/app_state.h` | The state the web UI reads and drives, owned by the sensor task |
| `main/web_ui.cpp` | HTTP server, JSON API, firmware upload, embedded page |
| `main/www/index.html` | The control panel; gzipped at build time and embedded |
| `main/Kconfig.projbuild` | S8 pins, poll interval, status LED |
| `partitions.csv` | 4 MB layout: dual OTA slots plus the `fctry` partition at `0x3E0000` |
| `secure/` | App signing key (gitignored) — the trust anchor for firmware uploads |
| `tools/_docker.sh` | Image pin (`espressif/esp-matter:release-v1.6`), container + device plumbing |
| `tools/` | Build wrapper, flashing, monitoring, credential generation |
