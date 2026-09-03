# CLion setup

ESP-IDF, esp-matter and the RISC-V toolchain live only inside
`espressif/esp-matter:release-v1.6` — nothing is installed on the host. A local
CMake reload therefore fails at `CMakeLists.txt:8` ("ESP_MATTER_PATH is not
set"). CLion has to run CMake *inside* the container, via a Docker toolchain.

Everything project-scoped is already configured in this folder. The toolchain
itself is an IDE-level setting, so it has to be created once by hand.

## One-time: create the Docker toolchain

Settings | Build, Execution, Deployment | Toolchains | **+** | Docker

| Field           | Value                                                                                     |
|-----------------|-------------------------------------------------------------------------------------------|
| Name            | `esp-matter Docker` (must match exactly — `cmake.xml` references it by name)               |
| Server          | Docker (already configured)                                                                 |
| Image           | `espressif/esp-matter:release-v1.6`                                                          |
| CMake           | `/usr/bin/cmake`                                                                             |
| Build Tool      | `/usr/bin/ninja`                                                                             |
| C Compiler      | `/opt/espressif/tools/tools/riscv32-esp-elf/esp-14.2.0_20260121/riscv32-esp-elf/bin/riscv32-esp-elf-gcc` |
| C++ Compiler    | `/opt/espressif/tools/tools/riscv32-esp-elf/esp-14.2.0_20260121/riscv32-esp-elf/bin/riscv32-esp-elf-g++` |
| Debugger        | `/opt/espressif/tools/tools/riscv32-esp-elf-gdb/17.1_20260402/riscv32-esp-elf-gdb/bin/riscv32-esp-elf-gdb` |

Leave Container Settings at the default — CLion mounts the project itself.

Then: Settings | Build, Execution, Deployment | CMake, select the `esp32c3`
profile, and Reload CMake Project.

## What is already configured

`cmake.xml` — a shared CMake profile named `esp32c3`:

- generation directory `cmake-build-debug`, kept separate from the `build/`
  tree that `./tools/idf.sh idf.py build` uses, so the IDE and the CLI never
  fight over one Ninja directory. Both read the same `sdkconfig`.
- `-DIDF_TARGET=esp32c3`.
- the environment that `idf.sh`/`esp-matter export.sh` would otherwise set:
  `IDF_PATH`, `ESP_MATTER_PATH`, `IDF_TOOLS_PATH`, `IDF_PYTHON_ENV_PATH`,
  `ESP_ROM_ELF_DIR`, `_PW_ACTUAL_ENVIRONMENT_ROOT` (gn/pigweed needs it for the
  chip build step), and a `PATH` containing the toolchain, OpenOCD and the IDF
  python env. CLion bypasses the image entrypoint (which is what normally
  sources the two `export.sh` scripts), so these are spelled out.

## Generated CHIP headers

A bare CMake configure is NOT enough for this project. connectedhomeip emits
19 `*BuildConfig.h` headers into `cmake-build-debug/esp-idf/chip/gen/include/`
as gn *build* actions, and `CHIPConfig.h` includes `core/CHIPBuildConfig.h`
unconditionally. Until they exist, CLion's compiler probe fails on the
esp_matter precompiled header and the whole reload aborts with
"Cannot get compiler information" — even though CMake itself configured fine.

They are cheap to produce (seconds; no compiling), and only need redoing if
`cmake-build-debug/` is deleted. CLion mounts the project at
`/tmp/esp32-c3-matter-co2`, so the paths baked into that build tree must match:

    docker run --rm --entrypoint /bin/bash \
      -e PATH="/opt/espressif/tools/tools/riscv32-esp-elf/esp-14.2.0_20260121/riscv32-esp-elf/bin:/opt/espressif/tools/python_env/idf5.5_py3.12_env/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/opt/espressif/esp-matter/connectedhomeip/connectedhomeip/.environment/cipd/packages/pigweed/" \
      -e _PW_ACTUAL_ENVIRONMENT_ROOT=/opt/espressif/esp-matter/connectedhomeip/connectedhomeip/.environment \
      -v "$PWD:/tmp/esp32-c3-matter-co2" \
      -w /tmp/esp32-c3-matter-co2/cmake-build-debug/esp-idf/chip \
      espressif/esp-matter:release-v1.6 \
      -c 'ninja -t targets all 2>/dev/null | grep "^gen/include/" | cut -d: -f1 | xargs ninja'

Run it from the project root, after the first CMake reload has created
`cmake-build-debug/esp-idf/chip`, then reload again.

These paths are version-pinned because the image tag is pinned. If
`_docker.sh` ever moves off `release-v1.6`, re-read them from the new image
(`docker run --rm <image> bash -c 'echo $PATH'`) and update this profile.

`misc.xml` — excludes `build/` (CLI build output) and `mfg/` (DAC private keys)
from indexing.

`runConfigurations/` — shell run configs under an **ESP-IDF** folder, all
wrapping the existing `tools/` scripts so behaviour matches the command line:
Build, Flash, Monitor, Flash + Monitor, Menuconfig, Size, Fullclean, and
Container shell. The interactive ones (flash, monitor, menuconfig, shell) run
in the terminal because they need a TTY.

Note that pressing CLion's own Build (⌘F9) builds the `cmake-build-debug` tree
with the toolchain's ninja, which is a second full build. For flashable output
use the **Build** run config, which drives `idf.py` in the usual way.

## Not shared

The repo `.gitignore` ignores `.idea/` wholesale, so none of this is committed.
To share it, replace that entry with the usual per-file ignores (`.idea/workspace.xml`,
`.idea/shelf/`, ...) — `.idea/.gitignore` already lists them.
