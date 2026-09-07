/*
 * Senseair S8 CO2 sensor driver (Modbus RTU over UART).
 *
 * The S8 speaks plain Modbus RTU at 9600 8N1 and answers on any slave address
 * (0xFE is used by convention). Measurements live in input registers (0x04);
 * calibration and the ABC period are holding registers (0x03 / 0x06).
 */
#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Baud rate is fixed in the sensor's firmware and cannot be changed. */
#define S8_BAUDRATE 9600

/* MeterStatus (IR1) bits worth acting on. */
#define S8_MASK_METER_FATAL_ERROR             0x0001
#define S8_MASK_METER_OFFSET_REGULATION_ERROR 0x0002
#define S8_MASK_METER_ALGORITHM_ERROR         0x0004
#define S8_MASK_METER_OUTPUT_ERROR            0x0008
#define S8_MASK_METER_SELF_DIAG_ERROR         0x0010
#define S8_MASK_METER_OUT_OF_RANGE            0x0020
#define S8_MASK_METER_MEMORY_ERROR            0x0040

/* Any of these means the reported CO2 value must not be trusted. */
#define S8_MASK_METER_ANY_ERROR                                              \
    (S8_MASK_METER_FATAL_ERROR | S8_MASK_METER_OFFSET_REGULATION_ERROR |     \
     S8_MASK_METER_ALGORITHM_ERROR | S8_MASK_METER_OUTPUT_ERROR |            \
     S8_MASK_METER_SELF_DIAG_ERROR | S8_MASK_METER_OUT_OF_RANGE |            \
     S8_MASK_METER_MEMORY_ERROR)

/** Pins and UART number come from Kconfig (see main/Kconfig.projbuild). */
esp_err_t s8_init(void);

/**
 * Returns ESP_ERR_INVALID_STATE if the sensor reports an error in MeterStatus,
 * in which case *ppm is left untouched and the caller should publish null
 * rather than a stale or bogus number.
 */
esp_err_t s8_read_co2(uint16_t *ppm);

esp_err_t s8_read_meter_status(uint16_t *status);

/** Encoded as main.sub in the two bytes. */
esp_err_t s8_read_firmware_version(uint16_t *version);

esp_err_t s8_read_sensor_id(uint32_t *sensor_id);

/** Useful as a startup sanity check. */
void s8_log_device_info(void);

/* ABC (Automatic Baseline Calibration) period, in hours. */
#define S8_ABC_PERIOD_DEFAULT_HOURS 180 /* 7.5 days, the sensor's own default */
#define S8_ABC_PERIOD_MAX_HOURS     4800
#define S8_ABC_DISABLED             0

/**
 * Run a manual background calibration.
 *
 * The sensor takes whatever it is measuring at that moment and defines it as
 * 400 ppm, so it must be in fresh air and settled before this is called. Note the
 * target is exactly 400 ppm while real outdoor air is now above 420 ppm, so a freshly
 * calibrated sensor reads slightly low against outdoor reference.
 *
 * Blocks for up to ~15 s waiting for the sensor to confirm, since the calibration is
 * applied on its next measurement cycle. ESP_ERR_TIMEOUT means the acknowledgement
 * bit was not seen in time -- the calibration is unconfirmed, not necessarily undone.
 */
esp_err_t s8_calibrate_background(void);

/**
 * How long to leave the sensor alone after a calibration before its reading means
 * anything.
 *
 * The CO2 value lives in an input register that the S8 only rewrites at the end of a
 * measurement cycle (~4 s). The calibration acknowledgement arrives before that
 * register catches up, so reading it straight away returns the last *pre*-calibration
 * measurement -- which is why the before and after readings used to be identical.
 * Two and a half cycles is enough to be certain of crossing a boundary.
 */
#define S8_POST_CALIBRATION_SETTLE_MS 10000

/** Read the ABC period in hours (0 means ABC is disabled). */
esp_err_t s8_get_abc_period(uint16_t *hours);

/**
 * Set the ABC period in hours; 0 disables ABC entirely.
 *
 * This writes to the sensor's own non-volatile memory and persists across power
 * cycles, so only call it on an explicit request -- never apply it from config on
 * every boot.
 */
esp_err_t s8_set_abc_period(uint16_t hours);

#ifdef __cplusplus
}
#endif
