/*
 * Senseair S8 CO2 sensor driver (Modbus RTU over UART).
 *
 * The S8 speaks plain Modbus RTU at 9600 8N1 and answers on any slave address
 * (0xFE is used by convention). All values of interest live in input registers,
 * read with function code 0x04.
 */
#pragma once

#include <stdbool.h>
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

/**
 * Bring up the UART used to talk to the sensor.
 *
 * Pins and UART number come from Kconfig (see main/Kconfig.projbuild).
 * Safe to call once at startup.
 */
esp_err_t s8_init(void);

/**
 * Read the current CO2 concentration in ppm (input register IR4).
 *
 * Returns ESP_ERR_INVALID_STATE if the sensor reports an error in MeterStatus,
 * in which case *ppm is left untouched and the caller should publish null
 * rather than a stale or bogus number.
 */
esp_err_t s8_read_co2(uint16_t *ppm);

/** Read MeterStatus (IR1). */
esp_err_t s8_read_meter_status(uint16_t *status);

/** Read the firmware version (IR29), encoded as main.sub in the two bytes. */
esp_err_t s8_read_firmware_version(uint16_t *version);

/** Read the 32-bit sensor ID (IR30 high, IR31 low). */
esp_err_t s8_read_sensor_id(uint32_t *sensor_id);

/** Read the 32-bit sensor type ID (IR26 high, IR27 low). */
esp_err_t s8_read_sensor_type_id(uint32_t *type_id);

/** Log firmware version, sensor ID and type ID — useful as a startup sanity check. */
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
 * applied on its next measurement cycle. Returns ESP_ERR_TIMEOUT if the sensor never
 * sets the acknowledgement bit, meaning the calibration did NOT take effect.
 */
esp_err_t s8_calibrate_background(void);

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
