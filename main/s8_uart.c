/*
 * Senseair S8 CO2 sensor driver (Modbus RTU over UART).
 *
 * Replaces the Arduino jcomas/S8_UART library with a direct ESP-IDF uart_driver
 * implementation. Register map per the Senseair S8 Modbus documentation:
 *
 *   IR1  0x0000  MeterStatus
 *   IR4  0x0003  Space CO2 (ppm)
 *   IR26 0x0019  Sensor type ID, high word
 *   IR27 0x001A  Sensor type ID, low word
 *   IR29 0x001C  Firmware version (main.sub)
 *   IR30 0x001D  Sensor ID, high word
 *   IR31 0x001E  Sensor ID, low word
 */

#include "s8_uart.h"

#include <inttypes.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "s8";

#define S8_UART_NUM       CONFIG_S8_UART_PORT_NUM
#define S8_RX_GPIO        CONFIG_S8_UART_RX_GPIO
#define S8_TX_GPIO        CONFIG_S8_UART_TX_GPIO
#define S8_TIMEOUT_MS     CONFIG_S8_UART_TIMEOUT_MS

/* The S8 answers on any slave address; 0xFE is the documented "any" address. */
#define MODBUS_ANY_ADDRESS                 0xFE
#define MODBUS_FUNC_READ_HOLDING_REGISTERS 0x03
#define MODBUS_FUNC_READ_INPUT_REGISTERS   0x04
#define MODBUS_FUNC_WRITE_SINGLE_REGISTER  0x06

#define MODBUS_IR_METER_STATUS   0x0000 /* IR1  */
#define MODBUS_IR_CO2            0x0003 /* IR4  */
#define MODBUS_IR_TYPE_ID_HIGH   0x0019 /* IR26 */
#define MODBUS_IR_FIRMWARE_VER   0x001C /* IR29 */
#define MODBUS_IR_SENSOR_ID_HIGH 0x001D /* IR30 */

#define MODBUS_HR_ACK         0x0000 /* HR1  acknowledgement flags   */
#define MODBUS_HR_SPECIAL_CMD 0x0001 /* HR2  special command         */
#define MODBUS_HR_ABC_PERIOD  0x001F /* HR32 ABC period, in hours    */

/* Special command: high byte 0x7C is "command", low byte the parameter. */
#define S8_CMD_BACKGROUND_CALIBRATION 0x7C06
/* Acknowledgement bit set once the background calibration has been performed. */
#define S8_ACK_BACKGROUND_CALIBRATION 0x0020

/* The sensor applies the calibration on its next measurement cycle (~4 s). */
#define S8_CALIBRATION_POLL_MS       1000
#define S8_CALIBRATION_POLL_ATTEMPTS 15

/* Request is always 8 bytes; response for N registers is 5 + 2N. */
#define S8_REQUEST_LEN     8
#define S8_MAX_RESPONSE_LEN 16
#define S8_RX_BUF_SIZE     256

static bool s_initialised = false;

/*
 * The sensor is read from more than one task: the polling task, and the button task
 * when it logs a snapshot. A Modbus transaction is a request followed by a matching
 * reply, so two tasks interleaving on the same UART would desynchronise the framing
 * and produce CRC errors or, worse, a reply attributed to the wrong request.
 *
 * Recursive because the public calls nest: s8_read_co2() checks the meter status
 * first, and s8_log_device_info() wants the whole block to be atomic.
 */
static SemaphoreHandle_t s_lock = NULL;

#define S8_LOCK()                                                                    \
    do {                                                                             \
        if (s_lock) {                                                                \
            xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);                          \
        }                                                                            \
    } while (0)

#define S8_UNLOCK()                                                                  \
    do {                                                                             \
        if (s_lock) {                                                                \
            xSemaphoreGiveRecursive(s_lock);                                         \
        }                                                                            \
    } while (0)

/* CRC-16/MODBUS: poly 0xA001 (reflected 0x8005), init 0xFFFF. */
static uint16_t modbus_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 0x0001) {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

esp_err_t s8_init(void)
{
    if (s_initialised) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateRecursiveMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "could not create sensor lock");
        return ESP_ERR_NO_MEM;
    }

    const uart_config_t config = {
        .baud_rate = S8_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(S8_UART_NUM, S8_RX_BUF_SIZE, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }

    err = uart_param_config(S8_UART_NUM, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_param_config failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Note the direction: the ESP's RX pin is wired to the sensor's TXD, and the
     * ESP's TX pin to the sensor's RXD. */
    err = uart_set_pin(S8_UART_NUM, S8_TX_GPIO, S8_RX_GPIO, UART_PIN_NO_CHANGE,
                       UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_set_pin failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "S8 UART%d up at %d baud (esp tx=GPIO%d -> s8 rxd, esp rx=GPIO%d <- s8 txd)",
             S8_UART_NUM, S8_BAUDRATE, S8_TX_GPIO, S8_RX_GPIO);

    s_initialised = true;
    return ESP_OK;
}

/* Issue one register-read request (function 0x03 or 0x04) and return the values. */
static esp_err_t s8_read_registers(uint8_t function, uint16_t start_reg, uint8_t count,
                                   uint16_t *out)
{
    if (!s_initialised) {
        return ESP_ERR_INVALID_STATE;
    }
    if (count == 0 || (size_t)(5 + 2 * count) > S8_MAX_RESPONSE_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t request[S8_REQUEST_LEN] = {
        MODBUS_ANY_ADDRESS,
        function,
        (uint8_t)(start_reg >> 8),
        (uint8_t)(start_reg & 0xFF),
        0x00,
        count,
    };
    const uint16_t req_crc = modbus_crc16(request, 6);
    request[6] = (uint8_t)(req_crc & 0xFF); /* CRC is little-endian on the wire */
    request[7] = (uint8_t)(req_crc >> 8);

    /* Drop anything stale so a previous timeout cannot desynchronise us. */
    uart_flush_input(S8_UART_NUM);

    const int written = uart_write_bytes(S8_UART_NUM, request, sizeof(request));
    if (written != (int)sizeof(request)) {
        ESP_LOGE(TAG, "short write to sensor (%d bytes)", written);
        return ESP_FAIL;
    }

    const size_t expected = 5 + 2 * (size_t)count;
    uint8_t response[S8_MAX_RESPONSE_LEN] = {0};
    const int read = uart_read_bytes(S8_UART_NUM, response, expected,
                                     pdMS_TO_TICKS(S8_TIMEOUT_MS));
    if (read < 0) {
        ESP_LOGE(TAG, "uart_read_bytes failed");
        return ESP_FAIL;
    }
    if ((size_t)read != expected) {
        ESP_LOGW(TAG, "timeout: expected %u bytes, got %d", (unsigned)expected, read);
        return ESP_ERR_TIMEOUT;
    }

    if (response[0] != MODBUS_ANY_ADDRESS || response[1] != function ||
        response[2] != (uint8_t)(2 * count)) {
        ESP_LOGW(TAG, "malformed response header %02x %02x %02x", response[0], response[1],
                 response[2]);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const uint16_t crc = modbus_crc16(response, expected - 2);
    const uint16_t crc_rx =
        (uint16_t)response[expected - 2] | ((uint16_t)response[expected - 1] << 8);
    if (crc != crc_rx) {
        ESP_LOGW(TAG, "CRC mismatch (computed 0x%04x, received 0x%04x)", crc, crc_rx);
        return ESP_ERR_INVALID_CRC;
    }

    for (uint8_t i = 0; i < count; i++) {
        out[i] = ((uint16_t)response[3 + 2 * i] << 8) | response[4 + 2 * i];
    }
    return ESP_OK;
}

/*
 * Issue a "write single register" request (function 0x06).
 *
 * The S8 acknowledges by echoing the request back verbatim, so the check is a
 * straight comparison rather than a parse.
 */
static esp_err_t s8_write_single_register(uint16_t reg, uint16_t value)
{
    if (!s_initialised) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t request[S8_REQUEST_LEN] = {
        MODBUS_ANY_ADDRESS,
        MODBUS_FUNC_WRITE_SINGLE_REGISTER,
        (uint8_t)(reg >> 8),
        (uint8_t)(reg & 0xFF),
        (uint8_t)(value >> 8),
        (uint8_t)(value & 0xFF),
    };
    const uint16_t crc = modbus_crc16(request, 6);
    request[6] = (uint8_t)(crc & 0xFF);
    request[7] = (uint8_t)(crc >> 8);

    uart_flush_input(S8_UART_NUM);

    const int written = uart_write_bytes(S8_UART_NUM, request, sizeof(request));
    if (written != (int)sizeof(request)) {
        ESP_LOGE(TAG, "short write to sensor (%d bytes)", written);
        return ESP_FAIL;
    }

    uint8_t response[S8_REQUEST_LEN] = {0};
    const int read = uart_read_bytes(S8_UART_NUM, response, sizeof(response),
                                     pdMS_TO_TICKS(S8_TIMEOUT_MS));
    if (read != (int)sizeof(response)) {
        ESP_LOGW(TAG, "write to register 0x%04x: expected an echo, got %d bytes", reg, read);
        return ESP_ERR_TIMEOUT;
    }
    if (memcmp(request, response, sizeof(request)) != 0) {
        ESP_LOGW(TAG, "write to register 0x%04x was not echoed back", reg);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

esp_err_t s8_read_meter_status(uint16_t *status)
{
    S8_LOCK();
    const esp_err_t err = s8_read_registers(MODBUS_FUNC_READ_INPUT_REGISTERS, MODBUS_IR_METER_STATUS, 1, status);
    S8_UNLOCK();
    return err;
}

esp_err_t s8_read_co2(uint16_t *ppm)
{
    S8_LOCK();

    uint16_t status = 0;
    esp_err_t err = s8_read_meter_status(&status);
    if (err == ESP_OK) {
        if (status & S8_MASK_METER_ANY_ERROR) {
            ESP_LOGW(TAG, "sensor reports MeterStatus 0x%04x, discarding reading", status);
            err = ESP_ERR_INVALID_STATE;
        } else {
            uint16_t value = 0;
            err = s8_read_registers(MODBUS_FUNC_READ_INPUT_REGISTERS, MODBUS_IR_CO2, 1, &value);
            if (err == ESP_OK) {
                *ppm = value;
            }
        }
    }

    S8_UNLOCK();
    return err;
}

esp_err_t s8_read_firmware_version(uint16_t *version)
{
    S8_LOCK();
    const esp_err_t err = s8_read_registers(MODBUS_FUNC_READ_INPUT_REGISTERS, MODBUS_IR_FIRMWARE_VER, 1, version);
    S8_UNLOCK();
    return err;
}

esp_err_t s8_read_sensor_id(uint32_t *sensor_id)
{
    uint16_t regs[2] = {0};
    S8_LOCK();
    const esp_err_t err = s8_read_registers(MODBUS_FUNC_READ_INPUT_REGISTERS, MODBUS_IR_SENSOR_ID_HIGH, 2, regs);
    S8_UNLOCK();
    if (err != ESP_OK) {
        return err;
    }
    *sensor_id = ((uint32_t)regs[0] << 16) | regs[1];
    return ESP_OK;
}

esp_err_t s8_read_sensor_type_id(uint32_t *type_id)
{
    uint16_t regs[2] = {0};
    S8_LOCK();
    const esp_err_t err = s8_read_registers(MODBUS_FUNC_READ_INPUT_REGISTERS, MODBUS_IR_TYPE_ID_HIGH, 2, regs);
    S8_UNLOCK();
    if (err != ESP_OK) {
        return err;
    }
    *type_id = ((uint32_t)regs[0] << 16) | regs[1];
    return ESP_OK;
}

void s8_log_device_info(void)
{
    /* Held across the whole block so the reported values describe one moment. */
    S8_LOCK();

    uint16_t firmware = 0;
    if (s8_read_firmware_version(&firmware) == ESP_OK) {
        ESP_LOGI(TAG, "firmware version: %u.%u", firmware >> 8, firmware & 0xFF);
    } else {
        ESP_LOGW(TAG, "could not read firmware version — check wiring and pin config");
    }

    uint32_t sensor_id = 0;
    if (s8_read_sensor_id(&sensor_id) == ESP_OK) {
        ESP_LOGI(TAG, "sensor ID: 0x%08" PRIx32, sensor_id);
    }

    uint32_t type_id = 0;
    if (s8_read_sensor_type_id(&type_id) == ESP_OK) {
        ESP_LOGI(TAG, "sensor type ID: 0x%08" PRIx32, type_id);
    }

    uint16_t status = 0;
    if (s8_read_meter_status(&status) == ESP_OK) {
        ESP_LOGI(TAG, "meter status: 0x%04x%s", status,
                 (status & S8_MASK_METER_ANY_ERROR) ? " (ERROR FLAGS SET)" : " (ok)");
    }

    S8_UNLOCK();
}

esp_err_t s8_calibrate_background(void)
{
    /*
     * The lock is held across the whole handshake -- clear flags, send command, wait
     * for the acknowledgement. A CO2 poll landing in the middle would consume the
     * reply to one of these writes and desynchronise the exchange.
     */
    S8_LOCK();

    esp_err_t err = s8_write_single_register(MODBUS_HR_ACK, 0x0000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not clear acknowledgement flags");
    } else {
        err = s8_write_single_register(MODBUS_HR_SPECIAL_CMD, S8_CMD_BACKGROUND_CALIBRATION);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "sensor rejected the background calibration command");
        }
    }

    if (err == ESP_OK) {
        /* Not confirmed until the sensor sets the bit; assume failure until then. */
        err = ESP_ERR_TIMEOUT;
        for (int attempt = 0; attempt < S8_CALIBRATION_POLL_ATTEMPTS; attempt++) {
            vTaskDelay(pdMS_TO_TICKS(S8_CALIBRATION_POLL_MS));

            uint16_t ack = 0;
            if (s8_read_registers(MODBUS_FUNC_READ_HOLDING_REGISTERS, MODBUS_HR_ACK, 1, &ack) ==
                    ESP_OK &&
                (ack & S8_ACK_BACKGROUND_CALIBRATION)) {
                err = ESP_OK;
                break;
            }
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "sensor never acknowledged the calibration; it did NOT take effect");
        }
    }

    S8_UNLOCK();
    return err;
}

esp_err_t s8_get_abc_period(uint16_t *hours)
{
    S8_LOCK();
    const esp_err_t err =
        s8_read_registers(MODBUS_FUNC_READ_HOLDING_REGISTERS, MODBUS_HR_ABC_PERIOD, 1, hours);
    S8_UNLOCK();
    return err;
}

esp_err_t s8_set_abc_period(uint16_t hours)
{
    if (hours > S8_ABC_PERIOD_MAX_HOURS) {
        return ESP_ERR_INVALID_ARG;
    }

    S8_LOCK();
    const esp_err_t err = s8_write_single_register(MODBUS_HR_ABC_PERIOD, hours);
    S8_UNLOCK();
    return err;
}
