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

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <sdkconfig.h>

#include <app/clusters/air-quality-server/AirQualityCluster.h>
#include <app/server/CommissioningWindowManager.h>
#include <app/server/Server.h>
#include <data_model_provider/esp_matter_data_model_provider.h>
#include <driver/gpio.h>
#include <driver/temperature_sensor.h>
#include <esp_private/esp_clk.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_matter.h>
#if CONFIG_ENABLE_CHIP_SHELL
#include <esp_matter_console.h>
#endif
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include "s8_uart.h"

static const char *TAG = "app_main";

using namespace esp_matter;
using namespace esp_matter::attribute;
using namespace esp_matter::cluster;
using namespace esp_matter::endpoint;
using namespace chip::app::Clusters;

/* The Senseair S8 measures 0..10000 ppm. */
static constexpr float kCo2MinPpm = 0.0f;
static constexpr float kCo2MaxPpm = 10000.0f;

/* Endpoint 1 holds the air quality sensor; endpoint 0 is always the root node. */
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

/* Read from both the polling task and the button task, so guard it. */
static SemaphoreHandle_t s_temp_sensor_lock = nullptr;

/*
 * Note this is the ESP32-C3 die temperature, not ambient: it sits well above room
 * temperature because the CPU and the Wi-Fi radio heat the package. It is useful for
 * spotting thermal drift or a poorly ventilated enclosure, not for measuring the room
 * -- which is why it is logged rather than published as a Matter temperature sensor.
 */
static bool read_core_temperature(float *celsius)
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
    if (read_core_temperature(&celsius)) {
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
    gpio_set_level((gpio_num_t)CONFIG_STATUS_LED_GPIO, on ? 0 : 1);
#else
    gpio_set_level(static_cast<gpio_num_t>(CONFIG_STATUS_LED_GPIO), on ? 1 : 0);
#endif
}
#else
static void status_led_init(void) {}
static void status_led_set(bool) {}
#endif

/*
 * Status LED:
 *   blinking  - not commissioned yet
 *   on        - commissioned, joining the network
 *   off       - commissioned and on the network (the normal resting state)
 */
typedef enum {
    LED_UNCOMMISSIONED,
    LED_CONNECTING,
    LED_CONNECTED,
} led_state_t;

static led_state_t current_led_state(void)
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

/*
 * BOOT button on GPIO 9, mirroring the previous Arduino build: a short press logs a
 * sensor snapshot to the console, holding for 5 seconds factory resets the device.
 */
#define BOOT_BUTTON_GPIO      9
#define FACTORY_RESET_HOLD_MS 5000
#define BUTTON_DEBOUNCE_MS    50

/*
 * What the old build printed from onLightChange() on a short press. The factory
 * partition is untouched by a factory reset, so this stays useful for identifying a
 * unit on the bench.
 */
static void log_sensor_snapshot(void)
{
    log_core_temperature();
    ESP_LOGI(TAG, "Core frequency: %d MHz", esp_clk_cpu_freq() / 1000000);

    s8_log_device_info();

    uint16_t ppm = 0;
    if (s8_read_co2(&ppm) == ESP_OK) {
        ESP_LOGI(TAG, "CO2: %u ppm", ppm);
    } else {
        ESP_LOGW(TAG, "CO2: read failed");
    }
}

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
        const bool pressed = gpio_get_level(static_cast<gpio_num_t>(BOOT_BUTTON_GPIO)) == 0;
        const int64_t now = esp_timer_get_time();

        if (pressed) {
            if (pressed_at < 0) {
                pressed_at = now;
                reset_fired = false;
            } else if (!reset_fired && (now - pressed_at) / 1000 >= FACTORY_RESET_HOLD_MS) {
                ESP_LOGW(TAG, "Button held for %d ms — factory resetting", FACTORY_RESET_HOLD_MS);
                /* Latch so releasing the button afterwards is not read as a short press. */
                reset_fired = true;
                esp_matter::factory_reset();
            }
        } else if (pressed_at >= 0) {
            const int64_t held_ms = (now - pressed_at) / 1000;
            if (!reset_fired && held_ms >= BUTTON_DEBOUNCE_MS) {
                ESP_LOGI(TAG, "Button released after %lld ms — logging a reading", held_ms);
                log_sensor_snapshot();
            }
            pressed_at = -1;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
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

static void sensor_task(void *)
{
    /* Give the sensor a moment to finish its own power-up before the first read. */
    vTaskDelay(pdMS_TO_TICKS(2000));
    s8_log_device_info();

    while (true) {
        log_core_temperature();

        uint16_t ppm = 0;
        const esp_err_t err = s8_read_co2(&ppm);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "CO2: %u ppm", ppm);
            publish_co2(s_air_quality_endpoint_id, true, ppm);
        } else {
            ESP_LOGW(TAG, "CO2 read failed (%s); reporting null", esp_err_to_name(err));
            publish_co2(s_air_quality_endpoint_id, false, 0);
        }
        vTaskDelay(pdMS_TO_TICKS(CONFIG_S8_POLL_INTERVAL_SECONDS * 1000));
    }
}


/* ---------------------------------------------------------------------------
 * Console commands
 * ------------------------------------------------------------------------ */

#if CONFIG_ENABLE_CHIP_SHELL

static void s8_console_usage(void)
{
    printf("Usage: matter esp s8 <command>\n"
           "  status          sensor identity, current reading and ABC period\n"
           "  calibrate       run a manual background calibration\n"
           "  abc             show the ABC period\n"
           "  abc <hours>     set the ABC period; 0 disables ABC (max %d)\n",
           S8_ABC_PERIOD_MAX_HOURS);
}

static esp_err_t s8_console_status(void)
{
    uint16_t firmware = 0;
    if (s8_read_firmware_version(&firmware) == ESP_OK) {
        printf("firmware      : %u.%u\n", firmware >> 8, firmware & 0xFF);
    }

    uint32_t sensor_id = 0;
    if (s8_read_sensor_id(&sensor_id) == ESP_OK) {
        printf("sensor id     : 0x%08" PRIx32 "\n", sensor_id);
    }

    uint16_t status = 0;
    if (s8_read_meter_status(&status) == ESP_OK) {
        printf("meter status  : 0x%04x%s\n", status,
               (status & S8_MASK_METER_ANY_ERROR) ? " (ERROR FLAGS SET)" : " (ok)");
    }

    uint16_t ppm = 0;
    if (s8_read_co2(&ppm) == ESP_OK) {
        printf("co2           : %u ppm\n", ppm);
    } else {
        printf("co2           : read failed\n");
    }

    uint16_t abc_hours = 0;
    if (s8_get_abc_period(&abc_hours) == ESP_OK) {
        if (abc_hours == S8_ABC_DISABLED) {
            printf("abc period    : disabled\n");
        } else {
            printf("abc period    : %u hours\n", abc_hours);
        }
    }

    float celsius = 0.0f;
    if (read_core_temperature(&celsius)) {
        printf("core temp     : %.1f C\n", celsius);
    }
    return ESP_OK;
}

static esp_err_t s8_console_calibrate(void)
{
    /*
     * Report the pre-calibration reading first: after this the sensor defines that
     * value as 400 ppm, so it is the only record of how far it was moved.
     */
    uint16_t before = 0;
    if (s8_read_co2(&before) == ESP_OK) {
        printf("reading before calibration: %u ppm\n", before);
    } else {
        printf("warning: could not read CO2 before calibrating\n");
    }

    printf("calibrating (the sensor must be in settled fresh air)...\n");
    const esp_err_t err = s8_calibrate_background();
    if (err != ESP_OK) {
        printf("calibration NOT CONFIRMED: %s\n", esp_err_to_name(err));
        if (err == ESP_ERR_TIMEOUT) {
            /*
             * A timeout only means the acknowledgement bit was not seen in time. The
             * sensor may still have calibrated, so do not claim the old calibration
             * survived -- saying so could prompt a second, compounding calibration.
             */
            printf("the sensor did not acknowledge in time; it may still have\n"
                   "calibrated. Check 'matter esp s8 status' before retrying, and\n"
                   "compare the reading against what it was before.\n");
        } else {
            printf("the command did not reach the sensor; calibration did not run\n");
        }
        return err;
    }

    printf("calibration acknowledged by the sensor\n");
    uint16_t after = 0;
    if (s8_read_co2(&after) == ESP_OK) {
        printf("reading after calibration : %u ppm\n", after);
    }
    printf("note: background calibration targets exactly 400 ppm, while outdoor air is\n"
           "      now above 420 ppm, so expect to read slightly low against outdoors\n");
    return ESP_OK;
}

static esp_err_t s8_console_abc(int argc, char **argv)
{
    if (argc < 2) {
        uint16_t hours = 0;
        const esp_err_t err = s8_get_abc_period(&hours);
        if (err != ESP_OK) {
            printf("could not read the ABC period: %s\n", esp_err_to_name(err));
            return err;
        }
        if (hours == S8_ABC_DISABLED) {
            printf("abc period: disabled\n");
        } else {
            printf("abc period: %u hours\n", hours);
        }
        return ESP_OK;
    }

    char *end = NULL;
    const long requested = strtol(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || requested < 0 || requested > S8_ABC_PERIOD_MAX_HOURS) {
        printf("invalid ABC period '%s'; expected 0..%d hours\n", argv[1],
               S8_ABC_PERIOD_MAX_HOURS);
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t err = s8_set_abc_period((uint16_t)requested);
    if (err != ESP_OK) {
        printf("could not set the ABC period: %s\n", esp_err_to_name(err));
        return err;
    }

    if (requested == S8_ABC_DISABLED) {
        printf("ABC disabled -- the sensor will no longer self-correct, so calibrate it\n"
               "manually from time to time\n");
    } else {
        printf("ABC period set to %ld hours\n", requested);
    }
    printf("(stored in the sensor's own memory; it survives a power cycle)\n");
    return ESP_OK;
}

static esp_err_t s8_console_handler(int argc, char **argv)
{
    if (argc < 1) {
        s8_console_usage();
        return ESP_OK;
    }
    if (strcmp(argv[0], "status") == 0) {
        return s8_console_status();
    }
    if (strcmp(argv[0], "calibrate") == 0) {
        return s8_console_calibrate();
    }
    if (strcmp(argv[0], "abc") == 0) {
        return s8_console_abc(argc, argv);
    }
    s8_console_usage();
    return ESP_OK;
}

static void s8_console_register(void)
{
    static const esp_matter::console::command_t s8_command = {
        .name = "s8",
        .description = "Senseair S8 sensor control. "
                       "Usage: matter esp s8 <status|calibrate|abc [hours]>",
        .handler = s8_console_handler,
    };
    esp_matter::console::init();
    esp_matter::console::add_commands(&s8_command, 1);
}

#endif // CONFIG_ENABLE_CHIP_SHELL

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
            break;
        case chip::DeviceLayer::InterfaceIpChangeType::kIpV4_Lost:
            s_have_ipv4 = false;
            break;
        case chip::DeviceLayer::InterfaceIpChangeType::kIpV6_Assigned:
            s_have_ipv6 = true;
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

    /* Logged periodically and on a short press; not fatal if it fails. */
    s_temp_sensor_lock = xSemaphoreCreateMutex();
    temperature_sensor_config_t temp_cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&temp_cfg, &s_temp_sensor) != ESP_OK ||
        temperature_sensor_enable(s_temp_sensor) != ESP_OK) {
        ESP_LOGW(TAG, "Core temperature sensor unavailable");
        s_temp_sensor = nullptr;
    }

    ESP_ERROR_CHECK(s8_init());

    /* Root node on endpoint 0. */
    node::config_t node_config;
    node_t *node = node::create(&node_config, app_attribute_update_cb, app_identification_cb);
    if (node == nullptr) {
        ESP_LOGE(TAG, "Failed to create Matter node");
        abort();
    }

    /* Air quality sensor on endpoint 1. Brings in the mandatory AirQuality cluster. */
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

    /* CO2 concentration, in ppm, on the same endpoint. */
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

#if CONFIG_ENABLE_CHIP_SHELL
    s8_console_register();
#endif

    xTaskCreate(sensor_task, "s8_poll", 4096, nullptr, 5, nullptr);
    xTaskCreate(button_task, "button", 4096, nullptr, 5, nullptr);
    xTaskCreate(status_led_task, "status_led", 2048, nullptr, 4, nullptr);
}
