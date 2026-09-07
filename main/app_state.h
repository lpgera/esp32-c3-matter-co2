/*
 * The slice of application state the web UI reads and drives.
 *
 * Everything here is implemented in app_main.cpp and owned by the sensor task.
 * The HTTP handlers must never touch the S8 directly: s8_transact() blocks for up
 * to CONFIG_S8_UART_TIMEOUT_MS per register and serialises against the poll loop,
 * so a status page that read the sensor inline would hold one of only two sockets
 * for seconds at a time. The sensor task keeps a snapshot instead, and the
 * handlers copy it.
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CALIB_IDLE,
    CALIB_RUNNING,
    CALIB_OK,
    CALIB_TIMEOUT,
    CALIB_FAILED,
} calib_state_t;

typedef struct {
    /* Latest poll. `valid` is false when the sensor reported an error or did not
     * answer, in which case `ppm` is stale and must not be shown as current. */
    bool     have_reading;
    bool     valid;
    uint16_t ppm;
    uint16_t meter_status;
    int64_t  read_at_us;

    /* Read once at startup; the sensor cannot change these. */
    bool     have_identity;
    uint16_t firmware;
    uint32_t sensor_id;

    /* Mirrors the sensor's own non-volatile ABC period. */
    bool     have_abc;
    uint16_t abc_hours;

    calib_state_t calib_state;
    bool     calib_have_before;
    uint16_t calib_before_ppm;
    bool     calib_have_after;
    uint16_t calib_after_ppm;
} app_snapshot_t;

/** Copy the current snapshot. Safe from any task, never blocks on the sensor. */
void app_state_get(app_snapshot_t *out);

/** ESP32-C3 die temperature. False if the sensor is unavailable. */
bool app_read_core_temperature(float *celsius);

/** Whether Matter has at least one fabric. */
bool app_is_commissioned(void);

/**
 * The AirQuality band this reading maps to, as published over Matter -- "Good",
 * "Fair", "Moderate", "Poor", "VeryPoor" or "ExtremelyPoor". Sharing this with the
 * page keeps the thresholds in one place.
 */
const char *app_air_quality_name(uint16_t ppm);

/**
 * Ask the sensor task to run a background calibration and return immediately.
 * ESP_ERR_INVALID_STATE if one is already running.
 */
esp_err_t app_request_calibration(void);

/**
 * Write the ABC period through to the sensor's own non-volatile memory and
 * refresh the snapshot.
 *
 * Unlike the reads, this does go out over the UART from the calling task -- it is
 * a single Modbus write for an explicit user action, not a polled value.
 * ESP_ERR_INVALID_STATE while a calibration is running, so the two cannot
 * interleave on the bus.
 */
esp_err_t app_set_abc_period(uint16_t hours);

#ifdef __cplusplus
}
#endif
