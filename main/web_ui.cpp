#include "web_ui.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_matter.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <platform/CHIPDeviceLayer.h>

#include "app_state.h"
#include "s8_uart.h"

static const char *TAG = "web_ui";

static httpd_handle_t s_server = nullptr;

/* main/www/index.html, gzipped at build time -- see main/CMakeLists.txt. */
extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[] asm("_binary_index_html_gz_end");

/* Every request body we accept is a single small object, so this is generous. */
#define MAX_BODY_LEN 128

/* ---------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------ */

static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *root)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    /* The page polls; letting a proxy or the browser cache this would freeze it. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

/** {"error": "..."} with the given status line. */
static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    cJSON_AddStringToObject(root, "error", message);
    return send_json(req, status, root);
}

/** {"ok": true, ...} */
static esp_err_t send_ok(httpd_req_t *req, const char *status)
{
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, status, root);
}

/**
 * Read the whole request body into `buf`. Returns nullptr (and answers the
 * request) on a body that is too large, truncated, or not a JSON object.
 */
static cJSON *read_json_body(httpd_req_t *req, char *buf, size_t buf_len)
{
    if (req->content_len >= buf_len) {
        send_error(req, "413 Payload Too Large", "request body too large");
        return nullptr;
    }

    size_t received = 0;
    while (received < req->content_len) {
        const int n = httpd_req_recv(req, buf + received, req->content_len - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            send_error(req, "400 Bad Request", "could not read the request body");
            return nullptr;
        }
        received += (size_t)n;
    }
    buf[received] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (root == nullptr || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        send_error(req, "400 Bad Request", "expected a JSON object");
        return nullptr;
    }
    return root;
}

/*
 * Reboots and factory resets are deferred so httpd_resp_sendstr() has flushed the
 * response first -- restarting inside the handler truncates it and the page never
 * learns the request succeeded.
 */
#define DEFERRED_ACTION_DELAY_MS 500

static void deferred_restart(void *)
{
    ESP_LOGW(TAG, "Rebooting on web request");
    esp_restart();
}

static void deferred_factory_reset(void *)
{
    ESP_LOGW(TAG, "Factory resetting on web request");
    /*
     * Hand off to the CHIP task: this erases NVS and tears down the fabric, which
     * wants more stack than the esp_timer task's 3584 bytes.
     */
    chip::DeviceLayer::SystemLayer().ScheduleLambda([]() { esp_matter::factory_reset(); });
}

/**
 * Arm `timer` to fire once, creating it on first use. Re-arming an already-armed
 * timer is success, not an error: the caller asked for something that is already
 * about to happen.
 */
static esp_err_t schedule_deferred(esp_timer_handle_t *timer, esp_timer_cb_t callback,
                                   const char *name)
{
    if (*timer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = callback;
        args.name = name;
        const esp_err_t err = esp_timer_create(&args, timer);
        if (err != ESP_OK) {
            return err;
        }
    }

    const esp_err_t err = esp_timer_start_once(*timer, (uint64_t)DEFERRED_ACTION_DELAY_MS * 1000);
    return err == ESP_ERR_INVALID_STATE ? ESP_OK : err;
}

/* ---------------------------------------------------------------------------
 * Status
 * ------------------------------------------------------------------------ */

static const char *calib_state_name(calib_state_t state)
{
    switch (state) {
    case CALIB_IDLE:    return "idle";
    case CALIB_RUNNING: return "running";
    case CALIB_OK:      return "ok";
    case CALIB_TIMEOUT: return "timeout";
    case CALIB_FAILED:  return "failed";
    }
    return "unknown";
}

/** Decode the MeterStatus bits into an array of names, empty when all is well. */
static cJSON *meter_status_flags(uint16_t status)
{
    static const struct {
        uint16_t mask;
        const char *name;
    } kFlags[] = {
        {S8_MASK_METER_FATAL_ERROR, "fatal error"},
        {S8_MASK_METER_OFFSET_REGULATION_ERROR, "offset regulation error"},
        {S8_MASK_METER_ALGORITHM_ERROR, "algorithm error"},
        {S8_MASK_METER_OUTPUT_ERROR, "output error"},
        {S8_MASK_METER_SELF_DIAG_ERROR, "self-diagnostics error"},
        {S8_MASK_METER_OUT_OF_RANGE, "out of range"},
        {S8_MASK_METER_MEMORY_ERROR, "memory error"},
    };

    cJSON *flags = cJSON_CreateArray();
    if (flags == nullptr) {
        return nullptr;
    }
    for (auto kFlag : kFlags) {
        if (status & kFlag.mask) {
            cJSON_AddItemToArray(flags, cJSON_CreateString(kFlag.name));
        }
    }
    return flags;
}

/*
 * RSSI in dBm is meaningless to most people; these are the usual rules of thumb
 * for 2.4 GHz. Anything at or below -80 dBm is where a Matter subscription starts
 * dropping out.
 */
static const char *rssi_quality(int8_t rssi)
{
    if (rssi >= -55) return "excellent";
    if (rssi >= -67) return "good";
    if (rssi >= -75) return "fair";
    return "weak";
}

static void add_sensor(cJSON *root, const app_snapshot_t *snap)
{
    cJSON *sensor = cJSON_AddObjectToObject(root, "sensor");
    if (sensor == nullptr) {
        return;
    }

    cJSON_AddBoolToObject(sensor, "valid", snap->have_reading && snap->valid);
    if (snap->have_reading && snap->valid) {
        cJSON_AddNumberToObject(sensor, "ppm", snap->ppm);
        cJSON_AddStringToObject(sensor, "air_quality", app_air_quality_name(snap->ppm));
    } else {
        cJSON_AddNullToObject(sensor, "ppm");
        cJSON_AddNullToObject(sensor, "air_quality");
    }

    if (snap->have_reading) {
        /* How stale the reading is, so the page can say so rather than implying
         * a dead sensor is reporting live numbers. */
        cJSON_AddNumberToObject(sensor, "age_s",
                                (double)(esp_timer_get_time() - snap->read_at_us) / 1000000.0);
        cJSON_AddNumberToObject(sensor, "meter_status", snap->meter_status);
        cJSON_AddItemToObject(sensor, "meter_status_flags",
                              meter_status_flags(snap->meter_status));
    } else {
        cJSON_AddNullToObject(sensor, "age_s");
        cJSON_AddNullToObject(sensor, "meter_status");
    }

    if (snap->have_identity) {
        char firmware[16];
        snprintf(firmware, sizeof(firmware), "%u.%u", snap->firmware >> 8,
                 snap->firmware & 0xFF);
        cJSON_AddStringToObject(sensor, "firmware", firmware);

        char sensor_id[16];
        snprintf(sensor_id, sizeof(sensor_id), "0x%08" PRIx32, snap->sensor_id);
        cJSON_AddStringToObject(sensor, "sensor_id", sensor_id);
    }

    if (snap->have_abc) {
        cJSON_AddNumberToObject(sensor, "abc_hours", snap->abc_hours);
    } else {
        cJSON_AddNullToObject(sensor, "abc_hours");
    }
    cJSON_AddNumberToObject(sensor, "abc_max_hours", S8_ABC_PERIOD_MAX_HOURS);
    cJSON_AddNumberToObject(sensor, "abc_default_hours", S8_ABC_PERIOD_DEFAULT_HOURS);
}

static void add_device(cJSON *root)
{
    cJSON *device = cJSON_AddObjectToObject(root, "device");
    if (device == nullptr) {
        return;
    }

    cJSON_AddNumberToObject(device, "uptime_s", (double)(esp_timer_get_time() / 1000000));

    float celsius = 0.0f;
    if (app_read_core_temperature(&celsius)) {
        cJSON_AddNumberToObject(device, "core_temp_c", celsius);
    } else {
        cJSON_AddNullToObject(device, "core_temp_c");
    }

    /* min_free is the low-water mark since boot -- the number that says whether
     * this firmware ever came close to the edge, which "free right now" does not. */
    cJSON_AddNumberToObject(device, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(device, "heap_min_free", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(device, "heap_largest_block",
                            heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    cJSON_AddStringToObject(device, "firmware_version", esp_app_get_description()->version);

    /* Which OTA slot is running. */
    const esp_partition_t *running = esp_ota_get_running_partition();
    cJSON_AddStringToObject(device, "running_partition", running ? running->label : "unknown");
}

static void add_network(cJSON *root)
{
    cJSON *net = cJSON_AddObjectToObject(root, "network");
    if (net == nullptr) {
        return;
    }

    cJSON_AddBoolToObject(net, "commissioned", app_is_commissioned());

    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        /* The SSID is not guaranteed to be NUL-terminated in the record. */
        char ssid[sizeof(ap.ssid) + 1] = {};
        memcpy(ssid, ap.ssid, sizeof(ap.ssid));
        cJSON_AddStringToObject(net, "ssid", ssid);
        cJSON_AddNumberToObject(net, "rssi", ap.rssi);
        cJSON_AddStringToObject(net, "quality", rssi_quality(ap.rssi));
        cJSON_AddNumberToObject(net, "channel", ap.primary);
    } else {
        cJSON_AddNullToObject(net, "ssid");
        cJSON_AddNullToObject(net, "rssi");
        cJSON_AddNullToObject(net, "quality");
    }

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip = {};
    if (netif != nullptr && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
        char addr[16];
        snprintf(addr, sizeof(addr), IPSTR, IP2STR(&ip.ip));
        cJSON_AddStringToObject(net, "ipv4", addr);
    } else {
        cJSON_AddNullToObject(net, "ipv4");
    }

    /*
     * Matter reaches the device over IPv6, so report the routable address when
     * there is one and fall back to link-local -- which is all a Thread-less
     * Wi-Fi device may have on a network without a v6 prefix.
     */
    esp_ip6_addr_t ip6 = {};
    bool have_ip6 = netif != nullptr && esp_netif_get_ip6_global(netif, &ip6) == ESP_OK;
    if (!have_ip6 && netif != nullptr) {
        have_ip6 = esp_netif_get_ip6_linklocal(netif, &ip6) == ESP_OK;
    }
    if (have_ip6) {
        char addr[48];
        snprintf(addr, sizeof(addr), IPV6STR, IPV62STR(ip6));
        cJSON_AddStringToObject(net, "ipv6", addr);
    } else {
        cJSON_AddNullToObject(net, "ipv6");
    }
}

static void add_calibration(cJSON *root, const app_snapshot_t *snap)
{
    cJSON *cal = cJSON_AddObjectToObject(root, "calibration");
    if (cal == nullptr) {
        return;
    }
    cJSON_AddStringToObject(cal, "state", calib_state_name(snap->calib_state));
    if (snap->calib_have_before) {
        cJSON_AddNumberToObject(cal, "before_ppm", snap->calib_before_ppm);
    }
    if (snap->calib_have_after) {
        cJSON_AddNumberToObject(cal, "after_ppm", snap->calib_after_ppm);
    }
}

static esp_err_t status_handler(httpd_req_t *req)
{
    app_snapshot_t snap;
    app_state_get(&snap);

    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    add_sensor(root, &snap);
    add_device(root);
    add_network(root);
    add_calibration(root, &snap);
    return send_json(req, "200 OK", root);
}

/* ---------------------------------------------------------------------------
 * Actions
 * ------------------------------------------------------------------------ */

static esp_err_t abc_handler(httpd_req_t *req)
{
    char buf[MAX_BODY_LEN];
    cJSON *root = read_json_body(req, buf, sizeof(buf));
    if (root == nullptr) {
        return ESP_OK; /* read_json_body already answered */
    }

    const cJSON *hours = cJSON_GetObjectItemCaseSensitive(root, "hours");
    if (!cJSON_IsNumber(hours)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "expected {\"hours\": <number>}");
    }
    const double requested = hours->valuedouble;
    cJSON_Delete(root);

    /* Reject non-integers explicitly rather than silently truncating: 12.5 hours
     * is a request the caller got wrong, not one to round. */
    if (requested != (double)(int)requested || requested < 0 ||
        requested > S8_ABC_PERIOD_MAX_HOURS) {
        char message[80];
        snprintf(message, sizeof(message), "hours must be a whole number from 0 to %d",
                 S8_ABC_PERIOD_MAX_HOURS);
        return send_error(req, "400 Bad Request", message);
    }

    const esp_err_t err = app_set_abc_period((uint16_t)requested);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict",
                          "a calibration is running; try again when it finishes");
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Setting the ABC period failed: %s", esp_err_to_name(err));
        return send_error(req, "502 Bad Gateway", "the sensor did not accept the new period");
    }
    ESP_LOGI(TAG, "ABC period set to %d hours over the web UI", (int)requested);
    return send_ok(req, "200 OK");
}

static esp_err_t calibrate_handler(httpd_req_t *req)
{
    const esp_err_t err = app_request_calibration();
    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict", "a calibration is already running");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not start the calibration");
    }
    ESP_LOGI(TAG, "Background calibration requested over the web UI");
    /* 202: accepted, not finished. The page polls /api/status for the outcome. */
    return send_ok(req, "202 Accepted");
}

static esp_err_t reboot_handler(httpd_req_t *req)
{
    static esp_timer_handle_t timer = nullptr;
    if (schedule_deferred(&timer, deferred_restart, "web_reboot") != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "could not schedule the reboot");
    }
    return send_ok(req, "200 OK");
}

static esp_err_t factory_reset_handler(httpd_req_t *req)
{
    static esp_timer_handle_t timer = nullptr;
    if (schedule_deferred(&timer, deferred_factory_reset, "web_freset") != ESP_OK) {
        return send_error(req, "500 Internal Server Error",
                          "could not schedule the factory reset");
    }
    return send_ok(req, "200 OK");
}

/* ---------------------------------------------------------------------------
 * Firmware upload
 *
 * The body is a raw signed application image (application/octet-stream), streamed
 * straight into whichever OTA slot is not running. Not multipart/form-data:
 * esp_http_server cannot parse it, and CONFIG_HTTPD_MAX_REQ_HDR_LEN is 512, so
 * picking boundaries out of the header buffer would be work for no gain.
 *
 * The gate on this endpoint is the image signature, not the network. With no
 * hardware secure boot, esp_ota_end() takes its trusted key digest from the running
 * app's own signature block, so an image signed by any other key is refused.
 * ------------------------------------------------------------------------ */

#define OTA_CHUNK_LEN 2048

/* Enough of the image to check the header before committing to the transfer:
 * esp_image_header_t (24) + esp_image_segment_header_t (8) puts esp_app_desc_t at
 * offset 0x20, and project_name sits 48 bytes into that. */
#define OTA_HEADER_MIN_LEN (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + \
                            sizeof(esp_app_desc_t))

/**
 * Reject an upload without draining the rest of the body.
 */
static esp_err_t reject_upload(httpd_req_t *req, const char *status, const char *message)
{
    ESP_LOGW(TAG, "Firmware upload rejected: %s", message);
    httpd_resp_set_hdr(req, "Connection", "close");
    send_error(req, status, message);
    return ESP_FAIL;
}

/** Sanity-check the start of the image so an obviously wrong file fails fast. */
static const char *validate_image_header(const uint8_t *buf, size_t len)
{
    if (len < OTA_HEADER_MIN_LEN) {
        return "the file is too small to be a firmware image";
    }
    if (buf[0] != ESP_IMAGE_HEADER_MAGIC) {
        return "not an ESP32 firmware image";
    }

    esp_app_desc_t desc;
    memcpy(&desc, buf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t),
           sizeof(desc));
    if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return "not an ESP32 firmware image";
    }

    /*
     * Refuse another project's binary by name. It would flash and boot perfectly
     * well, and take the sensor off the network with it.
     */
    const esp_app_desc_t *running = esp_app_get_description();
    if (strncmp(desc.project_name, running->project_name, sizeof(desc.project_name)) != 0) {
        return "that image is for a different project";
    }
    return nullptr;
}

static esp_err_t firmware_handler(httpd_req_t *req)
{
    const esp_partition_t *target = esp_ota_get_next_update_partition(nullptr);
    if (target == nullptr) {
        return reject_upload(req, "500 Internal Server Error", "no OTA slot available");
    }
    if (req->content_len == 0) {
        return reject_upload(req, "400 Bad Request", "empty request body");
    }
    if (req->content_len > target->size) {
        return reject_upload(req, "413 Payload Too Large",
                             "the image is larger than the firmware partition");
    }

    auto *buf = static_cast<uint8_t *>(malloc(OTA_CHUNK_LEN));
    if (buf == nullptr) {
        return reject_upload(req, "503 Service Unavailable", "not enough memory to receive it");
    }

    esp_ota_handle_t handle = 0;
    /*
     * OTA_WITH_SEQUENTIAL_WRITES erases a sector at a time as data arrives.
     * OTA_SIZE_UNKNOWN would erase all 1.875 MB up front and starve the idle task
     * well past the 5 s task watchdog.
     */
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        free(buf);
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return reject_upload(req, "500 Internal Server Error", "could not open the firmware slot");
    }

    ESP_LOGW(TAG, "Firmware upload started: %d bytes into %s", req->content_len, target->label);

    size_t received = 0;
    bool header_checked = false;
    const char *reject_reason = nullptr;

    while (received < req->content_len) {
        const size_t remaining = req->content_len - received;
        const int n = httpd_req_recv(req, reinterpret_cast<char *>(buf),
                                     remaining < OTA_CHUNK_LEN ? remaining : OTA_CHUNK_LEN);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            reject_reason = "the upload was interrupted";
            break;
        }

        if (!header_checked) {
            reject_reason = validate_image_header(buf, static_cast<size_t>(n));
            if (reject_reason != nullptr) {
                break;
            }
            header_checked = true;
        }

        err = esp_ota_write(handle, buf, static_cast<size_t>(n));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            reject_reason = "writing to flash failed";
            break;
        }
        received += static_cast<size_t>(n);
    }

    free(buf);

    if (reject_reason != nullptr) {
        esp_ota_abort(handle);
        return reject_upload(req, "400 Bad Request", reject_reason);
    }

    /* Signature and image verification happen here. */
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        return reject_upload(req, "400 Bad Request",
                             err == ESP_ERR_OTA_VALIDATE_FAILED
                                 ? "the image failed verification -- it is unsigned, signed with "
                                   "a different key, or corrupt"
                                 : "the device rejected the image");
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return reject_upload(req, "500 Internal Server Error",
                             "the image was written but could not be made bootable");
    }

    ESP_LOGW(TAG, "Firmware accepted into %s; rebooting", target->label);

    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "partition", target->label);
    cJSON_AddNumberToObject(root, "bytes", static_cast<double>(received));
    const esp_err_t sent = send_json(req, "200 OK", root);

    static esp_timer_handle_t timer = nullptr;
    schedule_deferred(&timer, deferred_restart, "web_ota");
    return sent;
}

/* ---------------------------------------------------------------------------
 * The page
 * ------------------------------------------------------------------------ */

static esp_err_t index_handler(httpd_req_t *req)
{
    const auto len = static_cast<size_t>(index_html_gz_end - index_html_gz_start);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    /*
     * The page is versioned with the firmware, so caching it would hide an
     * update behind a stale copy. It is only a couple of kilobytes.
     */
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, reinterpret_cast<const char *>(index_html_gz_start), len);
}

/* ---------------------------------------------------------------------------
 * Server
 * ------------------------------------------------------------------------ */

static const httpd_uri_t kRoutes[] = {
    {.uri = "/", .method = HTTP_GET, .handler = index_handler, .user_ctx = nullptr},
    {.uri = "/api/status", .method = HTTP_GET, .handler = status_handler, .user_ctx = nullptr},
    {.uri = "/api/abc", .method = HTTP_POST, .handler = abc_handler, .user_ctx = nullptr},
    {.uri = "/api/calibrate", .method = HTTP_POST, .handler = calibrate_handler, .user_ctx = nullptr},
    {.uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_handler, .user_ctx = nullptr},
    {.uri = "/api/factory-reset", .method = HTTP_POST, .handler = factory_reset_handler, .user_ctx = nullptr},
    {.uri = "/api/firmware", .method = HTTP_POST, .handler = firmware_handler, .user_ctx = nullptr},
};

#define ROUTE_COUNT (sizeof(kRoutes) / sizeof(kRoutes[0]))

esp_err_t web_ui_start()
{
    if (s_server != nullptr) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    /*
     * Limit to two sockets because we're short on RAM.
     */
    config.max_open_sockets = 2;
    config.lru_purge_enable = true;
    config.max_uri_handlers = ROUTE_COUNT;
    /*
     * 8192, not the usual 4096: RSA-3072 signature verification runs on this task
     * inside esp_ota_end() and wants several KB of temporaries. Overflowing here
     * would panic at the very end of an otherwise successful upload.
     */
    config.stack_size = 8192;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;

    const esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start the web UI: %s", esp_err_to_name(err));
        s_server = nullptr;
        return err;
    }

    for (const auto & kRoute : kRoutes) {
        const esp_err_t reg = httpd_register_uri_handler(s_server, &kRoute);
        if (reg != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register %s: %s", kRoute.uri, esp_err_to_name(reg));
            httpd_stop(s_server);
            s_server = nullptr;
            return reg;
        }
    }

    ESP_LOGI(TAG, "Web UI listening on port %d", config.server_port);
    return ESP_OK;
}
