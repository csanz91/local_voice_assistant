// IotCloud OTA: see ota.h.
#include "ota.h"
#include "device_mqtt.h"
#include "ota_policy.h"
#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "ota";

#define OTA_HOST "ota.iotcloud.es"
#define CONFIRM_AFTER_US (60LL * 1000 * 1000)       // MQTT up this long, boot healthy
#define CONFIRM_DEADLINE_US (10LL * 60 * 1000 * 1000) // after boot; then roll back

// ota.iotcloud.es serves a self-signed certificate (CN=ota.iotcloud.es, valid
// to 2124), the one IotCloud-arduino-lib pins; the IDF root bundle can't
// validate it.
extern const char ota_pem_start[] asm("_binary_ota_iotcloud_es_pem_start");

static portMUX_TYPE request_lock = portMUX_INITIALIZER_UNLOCKED;
static char requested[OTA_VERSION_MAX + 1]; // latest request (MQTT task)
static bool has_request;
static char installing[OTA_VERSION_MAX + 1]; // taken by chasqui_ota_ready
static atomic_bool boot_healthy;
static atomic_bool session_active;
// False while the running image awaits confirmation: until then the other
// slot holds the rollback target, so no update may overwrite it.
static atomic_bool settled = true;

static void publish_status(int code, const char *message, const char *version) {
    char payload[320];
    if (ota_status_json(payload, sizeof(payload), code, message, version))
        chasqui_mqtt_publish("ota/status", payload, 1, false);
    if (code == 200) ESP_LOGI(TAG, "%d %s (%s)", code, message, version ? version : "-");
    else ESP_LOGW(TAG, "%d %s (%s)", code, message, version ? version : "-");
}

static void confirm_task(void *arg) {
    (void)arg;
    const char *version = esp_app_get_description()->version;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const int64_t now = esp_timer_get_time();
        const long long up_since = chasqui_mqtt_connected_since_us();
        if (atomic_load(&boot_healthy) && up_since != 0 && now - up_since >= CONFIRM_AFTER_US) {
            const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            atomic_store(&settled, true);
            if (err != ESP_OK) ESP_LOGE(TAG, "confirming %s failed: %s", version, esp_err_to_name(err));
            // The real success signal: installed, rebooted and healthy. It also
            // makes IotCloud2 clear the retained request.
            else publish_status(200, "New image confirmed", version);
            vTaskDelete(NULL);
        }
        if (now >= CONFIRM_DEADLINE_US && !atomic_load(&session_active)) {
            ESP_LOGE(TAG, "new image %s never got healthy (boot ok=%d, mqtt up=%d): rolling back", version,
                     atomic_load(&boot_healthy), up_since != 0);
            if (up_since != 0) {
                // Online but unhealthy: say so. Offline, IotCloud2 notices the
                // old version coming back.
                publish_status(500, "New image failed its health check, rolling back", version);
                vTaskDelay(pdMS_TO_TICKS(1500));
            }
            esp_ota_mark_app_invalid_rollback_and_reboot();
            ESP_LOGE(TAG, "no previous image to roll back to; keeping %s", version);
            atomic_store(&settled, true);
            vTaskDelete(NULL);
        }
    }
}

static bool running_pending(void) {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

void chasqui_ota_log_running(void) {
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    ESP_LOGI(TAG, "running %s %s from %s%s%s%s", esp_app_get_description()->project_name,
             esp_app_get_description()->version, esp_ota_get_running_partition()->label,
             running_pending() ? ", pending verification" : "", invalid ? "; rolled back from " : "",
             invalid ? invalid->label : "");
}

void chasqui_ota_boot(void) {
    chasqui_ota_log_running();
    if (!running_pending()) return;
    atomic_store(&settled, false);
    // Low priority, own task: it must run even if the agent halts early.
    if (xTaskCreate(confirm_task, "ota_confirm", 4096, NULL, 2, NULL) != pdPASS)
        ESP_LOGE(TAG, "confirmation task failed to start; the bootloader rolls back on the next reset");
}

void chasqui_ota_note_healthy(void) { atomic_store(&boot_healthy, true); }

void chasqui_ota_set_session_active(bool active) { atomic_store(&session_active, active); }

void chasqui_ota_handle_request(const char *data, int len) {
    if (len == 0) return; // the server clearing the retained request
    if (!ota_version_valid(data, (size_t)len)) {
        publish_status(400, "Invalid version", NULL);
        return;
    }
    portENTER_CRITICAL(&request_lock);
    memcpy(requested, data, (size_t)len);
    requested[len] = '\0';
    has_request = true;
    portEXIT_CRITICAL(&request_lock);
    ESP_LOGI(TAG, "update to %.*s requested", len, data);
}

// True if version was installed here before and rolled back. The failed
// image's own descriptor says which version it was.
static bool rolled_back_from(const char *version) {
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    esp_app_desc_t desc;
    return invalid && esp_ota_get_partition_description(invalid, &desc) == ESP_OK &&
           strcmp(desc.version, version) == 0;
}

bool chasqui_ota_ready(void) {
    if (!atomic_load(&settled)) return false; // wait for the running image's verdict
    portENTER_CRITICAL(&request_lock);
    const bool has = has_request;
    if (has) {
        memcpy(installing, requested, sizeof(installing));
        has_request = false;
    }
    portEXIT_CRITICAL(&request_lock);
    if (!has) return false;

    const char *current = esp_app_get_description()->version;
    const int cmp = ota_version_compare(installing, current);
    if (cmp == 0) {
        // Normal after an update: the retained request is replayed on every
        // connect until the server clears it. Nothing to report.
        ESP_LOGI(TAG, "already on %s", current);
        return false;
    }
    if (cmp < 0) {
        publish_status(409, "Requested version is older than the running firmware", installing);
        return false;
    }
    // Don't reinstall an image that already failed here; a newer version goes
    // through. 410 also tells the server to drop the retained request.
    if (rolled_back_from(installing)) {
        publish_status(410, "This version already rolled back on this device", installing);
        return false;
    }
    return true;
}

static void fail(const char *what, esp_err_t err) {
    char message[96];
    snprintf(message, sizeof(message), "%s: %s", what, esp_err_to_name(err));
    publish_status(400, message, installing);
}

void chasqui_ota_run(void) {
    char url[160];
    snprintf(url, sizeof(url), "https://%s/%s/%s", OTA_HOST, CHASQUI_MODEL, installing);
    ESP_LOGI(TAG, "downloading %s", url);
    const esp_http_client_config_t http = {
        .url = url,
        .cert_pem = ota_pem_start,
        .timeout_ms = 15000,
        .keep_alive_enable = true,
        .disable_auto_redirect = true,
    };
    const esp_https_ota_config_t config = {.http_config = &http};
    const int64_t started = esp_timer_get_time();
    esp_https_ota_handle_t ota = NULL;
    esp_err_t err = esp_https_ota_begin(&config, &ota);
    if (err != ESP_OK) {
        fail("Download failed", err);
        return;
    }
    // The server holds every model's images: check this one is Chasqui's and
    // the version asked for before writing a byte of it.
    esp_app_desc_t desc;
    err = esp_https_ota_get_img_desc(ota, &desc);
    if (err != ESP_OK) {
        esp_https_ota_abort(ota);
        fail("Image header unreadable", err);
        return;
    }
    if (strcmp(desc.project_name, esp_app_get_description()->project_name) != 0 ||
        strcmp(desc.version, installing) != 0) {
        esp_https_ota_abort(ota);
        char message[192];
        snprintf(message, sizeof(message), "Image is %.32s %.32s, not %.32s %s", desc.project_name, desc.version,
                 esp_app_get_description()->project_name, installing);
        publish_status(400, message, installing);
        return;
    }
    int last_decile = -1;
    const int total = esp_https_ota_get_image_size(ota);
    while ((err = esp_https_ota_perform(ota)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        const int read = esp_https_ota_get_image_len_read(ota);
        const int decile = total > 0 ? read * 10 / total : -1;
        if (decile != last_decile) {
            last_decile = decile;
            ESP_LOGI(TAG, "%d%% (%d bytes)", decile * 10, read);
        }
    }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(ota)) {
        esp_https_ota_abort(ota);
        fail("Download interrupted", err != ESP_OK ? err : ESP_ERR_INVALID_SIZE);
        return;
    }
    err = esp_https_ota_finish(ota); // verifies the image, sets the boot slot
    if (err != ESP_OK) {
        fail("Image rejected", err);
        return;
    }
    ESP_LOGI(TAG, "installed %s in %lld s", installing, (long long)((esp_timer_get_time() - started) / 1000000));
    publish_status(200, "Update finished successfully. Restarting...", installing);
    vTaskDelay(pdMS_TO_TICKS(1500)); // let the status and the log line leave
    esp_restart();
}
