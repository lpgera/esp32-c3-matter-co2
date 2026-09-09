/*
 * Matter CO2 sensor — ESP32-C3 + Senseair S8.
 *
 * Exposes a real Matter Air Quality Sensor on endpoint 1, carrying:
 *   - the mandatory AirQuality cluster (a Good/Fair/.../ExtremelyPoor band), and
 *   - a CarbonDioxideConcentrationMeasurement cluster reporting ppm.
 *
 * Commissioning credentials (discriminator, passcode, DAC) are read from the
 * `fctry` partition, so every unit built from this firmware has its own unique
 * pairing code. See tools/mfg.sh.
 */

#include <cstdlib>

#include <sdkconfig.h>

#include <app/clusters/air-quality-server/AirQualityCluster.h>
#include <app/server/CommissioningWindowManager.h>
#include <app/server/Server.h>
#include <data_model_provider/esp_matter_data_model_provider.h>
#include <driver/gpio.h>
#include <driver/temperature_sensor.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_matter.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include "app_state.h"
#include "s8_uart.h"
#include "web_ui.h"

static const char *TAG = "app_main";

using namespace esp_matter;
using namespace esp_matter::attribute;
using namespace esp_matter::cluster;
using namespace esp_matter::endpoint;
using namespace chip::app::Clusters;

/* The Senseair S8 measures 0..10000 ppm. */
static constexpr float kCo2MinPpm = 0.0f;
static constexpr float kCo2MaxPpm = 10000.0f;

static uint16_t s_air_quality_endpoint_id = 0;

/*
 * Status LED inputs. s_commissioned is seeded from the fabric table at startup, since
 * kCommissioningComplete does not fire again on reboot; the rest are event driven.
 * Tracking v4 and v6 separately means losing one does not read as "offline".
 */
static volatile bool s_commissioned = false;
static volatile bool s_have_ipv4 = false;
static volatile bool s_have_ipv6 = false;

static temperature_sensor_handle_t s_temp_sensor = nullptr;

/* Read from both the polling task and the HTTP handlers, so guard it. */
static SemaphoreHandle_t s_temp_sensor_lock = nullptr;

/*
 * Everything the web UI reads about the sensor.
 */
static app_snapshot_t s_snapshot = {};
static SemaphoreHandle_t s_state_lock = nullptr;
static TaskHandle_t s_sensor_task = nullptr;

/* Held only for the few instructions it takes to touch s_snapshot. */
#define WITH_STATE_LOCK(body)                        \
    do {                                             \
        xSemaphoreTake(s_state_lock, portMAX_DELAY); \
        body;                                        \
        xSemaphoreGive(s_state_lock);                \
    } while (0)

extern "C" void app_state_get(app_snapshot_t *out)
{
    WITH_STATE_LOCK(*out = s_snapshot);
}

extern "C" bool app_read_core_temperature(float *celsius)
{
    if (s_temp_sensor == nullptr) {
        return false;
    }
    bool ok = false;
    if (s_temp_sensor_lock) {
        xSemaphoreTake(s_temp_sensor_lock, portMAX_DELAY);
    }
    ok = temperature_sensor_get_celsius(s_temp_sensor, celsius) == ESP_OK;
    if (s_temp_sensor_lock) {
        xSemaphoreGive(s_temp_sensor_lock);
    }
    return ok;
}

static void log_core_temperature()
{
    float celsius = 0.0f;
    if (app_read_core_temperature(&celsius)) {
        ESP_LOGI(TAG, "Core temperature: %.1f C", celsius);
    } else {
        ESP_LOGW(TAG, "Core temperature unavailable");
    }
}

/* ---------------------------------------------------------------------------
 * Status LED and factory-reset button
 * ------------------------------------------------------------------------ */

#if CONFIG_STATUS_LED_GPIO >= 0
static void status_led_init()
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_STATUS_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
}

static void status_led_set(const bool on)
{
#if CONFIG_STATUS_LED_ACTIVE_LOW
    gpio_set_level(static_cast<gpio_num_t>(CONFIG_STATUS_LED_GPIO), on ? 0 : 1);
#else
    gpio_set_level(static_cast<gpio_num_t>(CONFIG_STATUS_LED_GPIO), on ? 1 : 0);
#endif
}
#else
static void status_led_init(void) {}
static void status_led_set(bool) {}
#endif

typedef enum {
    LED_UNCOMMISSIONED,
    LED_CONNECTING,
    LED_CONNECTED,
} led_state_t;

static led_state_t current_led_state()
{
    if (!s_commissioned) {
        return LED_UNCOMMISSIONED;
    }
    if (!s_have_ipv4 && !s_have_ipv6) {
        return LED_CONNECTING;
    }
    return LED_CONNECTED;
}

static const char *led_state_name(led_state_t state)
{
    switch (state) {
    case LED_UNCOMMISSIONED: return "blinking (not commissioned)";
    case LED_CONNECTING:     return "on (joining network)";
    case LED_CONNECTED:      return "off (on network)";
    }
    return "unknown";
}

#define LED_BLINK_HALF_PERIOD_MS 500

static void status_led_task(void *)
{
    led_state_t last = LED_CONNECTED;
    bool first = true;
    bool blink_on = false;

    while (true) {
        const led_state_t state = current_led_state();
        if (first || state != last) {
            ESP_LOGI(TAG, "Status LED: %s", led_state_name(state));
            last = state;
            first = false;
            blink_on = false;
        }

        switch (state) {
        case LED_UNCOMMISSIONED:
            blink_on = !blink_on;
            status_led_set(blink_on);
            break;
        case LED_CONNECTING:
            status_led_set(true);
            break;
        case LED_CONNECTED:
            status_led_set(false);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(LED_BLINK_HALF_PERIOD_MS));
    }
}

#define BOOT_BUTTON_GPIO      9
#define FACTORY_RESET_HOLD_MS 5000

static void button_task(void *)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    int64_t pressed_at = -1;
    bool reset_fired = false;

    while (true) {
        if (gpio_get_level(static_cast<gpio_num_t>(BOOT_BUTTON_GPIO)) != 0) {
            pressed_at = -1;
        } else if (pressed_at < 0) {
            pressed_at = esp_timer_get_time();
            reset_fired = false;
        } else if (!reset_fired &&
                   (esp_timer_get_time() - pressed_at) / 1000 >= FACTORY_RESET_HOLD_MS) {
            ESP_LOGW(TAG, "Button held for %d ms — factory resetting", FACTORY_RESET_HOLD_MS);
            /* factory_reset() reboots asynchronously; latch so it is not called twice. */
            reset_fired = true;
            esp_matter::factory_reset();
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* ---------------------------------------------------------------------------
 * Mapping ppm to the Matter AirQuality enum
 * ------------------------------------------------------------------------ */

/*
 * Bands are the ones commonly used for indoor CO2: below ~800 ppm is well
 * ventilated, above ~2000 ppm is where concentration and comfort measurably
 * suffer. All six enum values are usable because the Fair, Moderate, VeryPoor
 * and ExtremelyPoor optional features are enabled on the cluster below.
 */
static AirQuality::AirQualityEnum air_quality_from_ppm(uint16_t ppm)
{
    if (ppm <= 800) {
        return AirQuality::AirQualityEnum::kGood;
    } else if (ppm <= 1000) {
        return AirQuality::AirQualityEnum::kFair;
    } else if (ppm <= 1500) {
        return AirQuality::AirQualityEnum::kModerate;
    } else if (ppm <= 2000) {
        return AirQuality::AirQualityEnum::kPoor;
    } else if (ppm <= 5000) {
        return AirQuality::AirQualityEnum::kVeryPoor;
    }
    return AirQuality::AirQualityEnum::kExtremelyPoor;
}

/* The same bands the controller sees, named for the status page. */
extern "C" const char *app_air_quality_name(uint16_t ppm)
{
    switch (air_quality_from_ppm(ppm)) {
    case AirQuality::AirQualityEnum::kGood:           return "Good";
    case AirQuality::AirQualityEnum::kFair:           return "Fair";
    case AirQuality::AirQualityEnum::kModerate:       return "Moderate";
    case AirQuality::AirQualityEnum::kPoor:           return "Poor";
    case AirQuality::AirQualityEnum::kVeryPoor:       return "Very poor";
    case AirQuality::AirQualityEnum::kExtremelyPoor:  return "Extremely poor";
    default:                                          return "Unknown";
    }
}

/* ---------------------------------------------------------------------------
 * Sensor polling
 * ------------------------------------------------------------------------ */

/*
 * Attribute updates must happen on the Matter thread, so the reading is handed
 * over with ScheduleLambda rather than written from this task directly.
 */
static void publish_co2(uint16_t endpoint_id, bool valid, uint16_t ppm)
{
    chip::DeviceLayer::SystemLayer().ScheduleLambda([endpoint_id, valid, ppm]() {
        esp_matter_attr_val_t co2_val =
            valid ? esp_matter_nullable_float(nullable<float>(static_cast<float>(ppm)))
                  : esp_matter_nullable_float(nullable<float>());
        attribute::update(endpoint_id, CarbonDioxideConcentrationMeasurement::Id,
                          CarbonDioxideConcentrationMeasurement::Attributes::MeasuredValue::Id,
                          &co2_val);

        /*
         * The AirQuality attribute is flagged ATTRIBUTE_FLAG_MANAGED_INTERNALLY, so
         * attribute::update() refuses it with ESP_ERR_NOT_SUPPORTED. The cluster
         * server owns the value and must be asked directly. esp-matter registers an
         * AirQualityCluster for this path in its init callback, so look that up.
         */
        const AirQuality::AirQualityEnum quality =
            valid ? air_quality_from_ppm(ppm) : AirQuality::AirQualityEnum::kUnknown;
        chip::app::ServerClusterInterface *iface =
            esp_matter::data_model::provider::get_instance().registry().Get(
                chip::app::ConcreteClusterPath(endpoint_id, AirQuality::Id));
        if (iface == nullptr) {
            ESP_LOGW(TAG, "AirQuality cluster not registered on endpoint %u", endpoint_id);
            return;
        }
        auto status = static_cast<chip::app::Clusters::AirQualityCluster *>(iface)->SetAirQuality(quality);
        if (status != chip::Protocols::InteractionModel::Status::Success) {
            ESP_LOGW(TAG, "SetAirQuality(%u) rejected with status %u", chip::to_underlying(quality),
                     chip::to_underlying(status));
        }
    });
}

static void read_sensor_identity()
{
    uint16_t firmware = 0;
    uint32_t sensor_id = 0;
    if (s8_read_firmware_version(&firmware) != ESP_OK ||
        s8_read_sensor_id(&sensor_id) != ESP_OK) {
        return;
    }
    WITH_STATE_LOCK({
        s_snapshot.have_identity = true;
        s_snapshot.firmware = firmware;
        s_snapshot.sensor_id = sensor_id;
    });
}

static void read_abc_period()
{
    uint16_t hours = 0;
    if (s8_get_abc_period(&hours) != ESP_OK) {
        return;
    }
    WITH_STATE_LOCK({
        s_snapshot.have_abc = true;
        s_snapshot.abc_hours = hours;
    });
}

/* False until the sensor has answered once. */
static bool s_published_reading = false;
/* How often to retry while waiting for that first answer. */
static constexpr uint32_t kFirstReadingRetryMs = 3000;

static void poll_sensor()
{
    uint16_t meter_status = 0;
    const bool have_status = s8_read_meter_status(&meter_status) == ESP_OK;

    uint16_t ppm = 0;
    const esp_err_t err = s8_read_co2(&ppm);
    const bool valid = err == ESP_OK;
    if (valid) {
        ESP_LOGI(TAG, "CO2: %u ppm", ppm);
        s_published_reading = true;
    } else if (s_published_reading) {
        ESP_LOGW(TAG, "CO2 read failed (%s); reporting null", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Waiting for the first reading (%s)", esp_err_to_name(err));
    }

    if (s_published_reading) {
        publish_co2(s_air_quality_endpoint_id, valid, ppm);
    }

    WITH_STATE_LOCK({
        s_snapshot.have_reading = true;
        s_snapshot.valid = valid;
        s_snapshot.read_at_us = esp_timer_get_time();
        if (valid) {
            s_snapshot.ppm = ppm;
        }
        if (have_status) {
            s_snapshot.meter_status = meter_status;
        }
    });
}

static void run_calibration()
{
    uint16_t before = 0;
    const bool have_before = s8_read_co2(&before) == ESP_OK;
    WITH_STATE_LOCK({
        s_snapshot.calib_have_before = have_before;
        s_snapshot.calib_before_ppm = before;
        s_snapshot.calib_have_after = false;
    });

    ESP_LOGW(TAG, "Running background calibration (the sensor must be in fresh air)");
    const esp_err_t err = s8_calibrate_background();

    calib_state_t state;
    if (err == ESP_OK) {
        state = CALIB_OK;
        ESP_LOGI(TAG, "Calibration acknowledged by the sensor");
    } else if (err == ESP_ERR_TIMEOUT) {
        state = CALIB_TIMEOUT;
        ESP_LOGE(TAG, "No acknowledgement in time; calibration unconfirmed");
    } else {
        state = CALIB_FAILED;
        ESP_LOGE(TAG, "Calibration did not run: %s", esp_err_to_name(err));
    }

    /*
     * Only worth an "after" reading if the calibration may actually have applied.
     * When the command never reached the sensor there is nothing to show, and
     * printing an unchanged number would imply a calibration had happened.
     */
    uint16_t after = 0;
    bool have_after = false;
    if (state != CALIB_FAILED) {
        vTaskDelay(pdMS_TO_TICKS(S8_POST_CALIBRATION_SETTLE_MS));
        have_after = s8_read_co2(&after) == ESP_OK;
        if (have_after) {
            ESP_LOGI(TAG, "Reading after calibration: %u ppm (was %u)", after, before);
        }
    }

    WITH_STATE_LOCK({
        s_snapshot.calib_state = state;
        s_snapshot.calib_have_after = have_after;
        s_snapshot.calib_after_ppm = after;
    });
}

static bool calibration_pending()
{
    bool pending = false;
    WITH_STATE_LOCK(pending = s_snapshot.calib_state == CALIB_RUNNING);
    return pending;
}

static bool identity_incomplete()
{
    bool incomplete = false;
    WITH_STATE_LOCK(incomplete = !s_snapshot.have_identity || !s_snapshot.have_abc);
    return incomplete;
}

static void sensor_task(void *)
{
    /* Give the sensor a moment to finish its own power-up before the first read. */
    vTaskDelay(pdMS_TO_TICKS(2000));
    s8_log_device_info();

    while (true) {
        /* Calibration first, so the poll that follows reports the new baseline
         * straight away rather than a reading up to one interval old. */
        if (calibration_pending()) {
            run_calibration();
        }

        /* Normally only the first pass does any work here. */
        if (identity_incomplete()) {
            read_sensor_identity();
            read_abc_period();
        }

        log_core_temperature();
        poll_sensor();

        /*
         * Retry quickly until the sensor first answers.
         */
        const uint32_t wait_ms = s_published_reading
                                     ? CONFIG_S8_POLL_INTERVAL_SECONDS * 1000
                                     : kFirstReadingRetryMs;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

/* ---------------------------------------------------------------------------
 * Actions the web UI drives (declared in app_state.h)
 * ------------------------------------------------------------------------ */

extern "C" bool app_is_commissioned(void)
{
    return s_commissioned;
}

extern "C" esp_err_t app_request_calibration(void)
{
    if (s_sensor_task == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    /* The idle -> running transition under the lock is what makes two concurrent
     * requests impossible; whichever loses sees RUNNING and is rejected. */
    bool started = false;
    WITH_STATE_LOCK({
        if (s_snapshot.calib_state != CALIB_RUNNING) {
            s_snapshot.calib_state = CALIB_RUNNING;
            s_snapshot.calib_have_before = false;
            s_snapshot.calib_have_after = false;
            started = true;
        }
    });
    if (!started) {
        return ESP_ERR_INVALID_STATE;
    }

    xTaskNotifyGive(s_sensor_task);
    return ESP_OK;
}

extern "C" esp_err_t app_set_abc_period(uint16_t hours)
{
    /* Refuse rather than interleave Modbus writes with a calibration in progress. */
    if (calibration_pending()) {
        return ESP_ERR_INVALID_STATE;
    }

    const esp_err_t err = s8_set_abc_period(hours);
    if (err != ESP_OK) {
        return err;
    }
    WITH_STATE_LOCK({
        s_snapshot.have_abc = true;
        s_snapshot.abc_hours = hours;
    });
    return ESP_OK;
}


/* ---------------------------------------------------------------------------
 * Matter plumbing
 * ------------------------------------------------------------------------ */

static void open_commissioning_window_if_necessary()
{
    if (chip::Server::GetInstance().GetFabricTable().FabricCount() != 0) {
        return;
    }
    chip::CommissioningWindowManager &mgr =
        chip::Server::GetInstance().GetCommissioningWindowManager();
    if (mgr.IsCommissioningWindowOpen()) {
        return;
    }
    const CHIP_ERROR err = mgr.OpenBasicCommissioningWindow(
        chip::System::Clock::Seconds16(300), chip::CommissioningWindowAdvertisement::kDnssdOnly);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Failed to open commissioning window: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::kCommissioningComplete:
        ESP_LOGI(TAG, "Commissioning complete");
        s_commissioned = true;
        break;
    case chip::DeviceLayer::DeviceEventType::kFailSafeTimerExpired:
        ESP_LOGI(TAG, "Commissioning failed, fail safe timer expired");
        break;
    case chip::DeviceLayer::DeviceEventType::kFabricRemoved:
        ESP_LOGI(TAG, "Fabric removed successfully");
        s_commissioned = false;
        open_commissioning_window_if_necessary();
        break;
    case chip::DeviceLayer::DeviceEventType::kInterfaceIpAddressChanged:
        switch (event->InterfaceIpAddressChanged.Type) {
        case chip::DeviceLayer::InterfaceIpChangeType::kIpV4_Assigned:
            s_have_ipv4 = true;
            web_ui_start();
            break;
        case chip::DeviceLayer::InterfaceIpChangeType::kIpV4_Lost:
            s_have_ipv4 = false;
            break;
        case chip::DeviceLayer::InterfaceIpChangeType::kIpV6_Assigned:
            s_have_ipv6 = true;
            web_ui_start();
            break;
        case chip::DeviceLayer::InterfaceIpChangeType::kIpV6_Lost:
            s_have_ipv6 = false;
            break;
        }
        break;

    case chip::DeviceLayer::DeviceEventType::kWiFiConnectivityChange:
        if (event->WiFiConnectivityChange.Result == chip::DeviceLayer::kConnectivity_Lost) {
            ESP_LOGI(TAG, "Wi-Fi connection lost");
            s_have_ipv4 = false;
            s_have_ipv6 = false;
        }
        break;

    case chip::DeviceLayer::DeviceEventType::kBLEDeinitialized:
        ESP_LOGI(TAG, "BLE deinitialized and memory reclaimed");
        break;
    default:
        break;
    }
}

static esp_err_t app_identification_cb(identification::callback_type_t type, uint16_t endpoint_id,
                                       uint8_t effect_id, uint8_t effect_variant, void *priv_data)
{
    ESP_LOGI(TAG, "Identification callback: type: %u, effect: %u, variant: %u", type, effect_id,
             effect_variant);
    return ESP_OK;
}

static esp_err_t app_attribute_update_cb(attribute::callback_type_t type, uint16_t endpoint_id,
                                         uint32_t cluster_id, uint32_t attribute_id,
                                         esp_matter_attr_val_t *val, void *priv_data)
{
    /* This device is read-only: nothing a controller writes needs handling. */
    return ESP_OK;
}

extern "C" void app_main()
{
    nvs_flash_init();

    status_led_init();
    status_led_set(false);

    /* Created before esp_matter::start(): an already-provisioned device can be
     * handed an address -- and so serve its first web request -- before app_main
     * reaches xTaskCreate() below. */
    s_state_lock = xSemaphoreCreateMutex();
    if (s_state_lock == nullptr) {
        ESP_LOGE(TAG, "Could not create the state lock");
        abort();
    }

    /* Not fatal: reads simply report failure if the sensor is unavailable. */
    s_temp_sensor_lock = xSemaphoreCreateMutex();
    temperature_sensor_config_t temp_cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&temp_cfg, &s_temp_sensor) != ESP_OK ||
        temperature_sensor_enable(s_temp_sensor) != ESP_OK) {
        ESP_LOGW(TAG, "Core temperature sensor unavailable");
        s_temp_sensor = nullptr;
    }

    ESP_ERROR_CHECK(s8_init());

    node::config_t node_config;
    node_t *node = node::create(&node_config, app_attribute_update_cb, app_identification_cb);
    if (node == nullptr) {
        ESP_LOGE(TAG, "Failed to create Matter node");
        abort();
    }

    air_quality_sensor::config_t aq_config;
    aq_config.air_quality.air_quality = chip::to_underlying(AirQuality::AirQualityEnum::kUnknown);
    endpoint_t *aq_endpoint = air_quality_sensor::create(node, &aq_config, ENDPOINT_FLAG_NONE, nullptr);
    if (aq_endpoint == nullptr) {
        ESP_LOGE(TAG, "Failed to create air_quality_sensor endpoint");
        abort();
    }
    s_air_quality_endpoint_id = endpoint::get_id(aq_endpoint);

    /*
     * Enable the optional AirQuality enum values. Without these features only
     * Unknown/Good/Poor are legal, which would make the bands in
     * air_quality_from_ppm() out of spec.
     */
    cluster_t *aq_cluster = cluster::get(aq_endpoint, AirQuality::Id);
    if (aq_cluster == nullptr) {
        ESP_LOGE(TAG, "AirQuality cluster missing on the air quality sensor endpoint");
        abort();
    }
    /*
     * These must be set before esp_matter::start(): the cluster server is constructed
     * from the feature map as it stands at registration time.
     */
    ESP_ERROR_CHECK(cluster::air_quality::feature::fair::add(aq_cluster));
    ESP_ERROR_CHECK(cluster::air_quality::feature::moderate::add(aq_cluster));
    ESP_ERROR_CHECK(cluster::air_quality::feature::very_poor::add(aq_cluster));
    ESP_ERROR_CHECK(cluster::air_quality::feature::extremely_poor::add(aq_cluster));

    carbon_dioxide_concentration_measurement::config_t co2_config;
    co2_config.measurement_medium =
        chip::to_underlying(CarbonDioxideConcentrationMeasurement::MeasurementMediumEnum::kAir);
    co2_config.feature_flags = cluster::concentration_measurement::feature::numeric_measurement::get_id();
    co2_config.features.numeric_measurement.measurement_unit =
        chip::to_underlying(CarbonDioxideConcentrationMeasurement::MeasurementUnitEnum::kPpm);
    co2_config.features.numeric_measurement.min_measured_value = nullable<float>(kCo2MinPpm);
    co2_config.features.numeric_measurement.max_measured_value = nullable<float>(kCo2MaxPpm);
    cluster_t *co2_cluster = carbon_dioxide_concentration_measurement::create(
        aq_endpoint, &co2_config, CLUSTER_FLAG_SERVER);
    if (co2_cluster == nullptr) {
        ESP_LOGE(TAG, "Failed to create carbon dioxide concentration cluster");
        abort();
    }

    ESP_LOGI(TAG, "Air quality sensor created on endpoint %u", s_air_quality_endpoint_id);

    const esp_err_t err = esp_matter::start(app_event_cb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Matter: %s", esp_err_to_name(err));
        abort();
    }

    /* Seed from the fabric table: kCommissioningComplete does not fire again on a
     * reboot, so an event-only LED would wrongly show "not commissioned". */
    {
        esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
        s_commissioned = chip::Server::GetInstance().GetFabricTable().FabricCount() > 0;
    }
    ESP_LOGI(TAG, "Commissioned: %s", s_commissioned ? "yes" : "no");

    xTaskCreate(sensor_task, "s8_poll", 4096, nullptr, 5, &s_sensor_task);
    xTaskCreate(button_task, "button", 4096, nullptr, 5, nullptr);
    xTaskCreate(status_led_task, "status_led", 2048, nullptr, 4, nullptr);
}
