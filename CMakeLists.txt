# Matter CO2 sensor — ESP32-C3 + Senseair S8
#
# esp-matter and connectedhomeip live in the Docker image, not in this repo;
# ESP_MATTER_PATH is exported by the image's entrypoint. See docker-compose.yml.
cmake_minimum_required(VERSION 3.5)

if(NOT DEFINED ENV{ESP_MATTER_PATH})
    message(FATAL_ERROR "ESP_MATTER_PATH is not set — build via ./tools/idf.sh")
endif(NOT DEFINED ENV{ESP_MATTER_PATH})

# PROJECT_VER is deliberately not set: ESP-IDF derives it from `git describe`, which
# makes the version the web UI and Matter controllers report actually track the build.
# A hard-coded string here would make every OTA look like the image it replaced.
set(PROJECT_VER_NUMBER 1)

set(ESP_MATTER_PATH $ENV{ESP_MATTER_PATH})
set(MATTER_SDK_PATH ${ESP_MATTER_PATH}/connectedhomeip/connectedhomeip)

# This must happen before IDF_TARGET is used.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(EXTRA_COMPONENT_DIRS
    "${MATTER_SDK_PATH}/config/esp32/components"
    "${ESP_MATTER_PATH}/components")

project(matter-co2)

idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-Os;-DCHIP_HAVE_CONFIG_H;-Wno-overloaded-virtual" APPEND)
idf_build_set_property(C_COMPILE_OPTIONS "-Os" APPEND)
# For RISCV chips, project_include.cmake sets -Wno-format, but does not clear various
# flags that depend on -Wformat
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-nonliteral;-Wno-format-security" APPEND)
