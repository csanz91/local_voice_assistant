// Serial provisioning + NVS-backed WiFi for USB-serial setup (tools/provision_device.py).
//
// Sends one line over USB-Serial-JTAG: "chasqui.config.v1 {json}\n".
// Stores WiFi/session/audio/profile settings in NVS and restarts. Factory
// images contain no secrets.
//
// The esp_wifi/nvs/cJSON/usb_serial_jtag APIs are far easier in C than through
// hand-written Zig bindings, so this lives here like session_http.c.

#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "profiles.h"
#include "session_http.h"
#include "provisioning_config.h"

static const char *TAG = "provisioning";

void chasqui_wifi_begin(void);
void chasqui_wifi_got_ip(void);
int32_t chasqui_wifi_next_attempt_ms(void);

#define NVS_NS "chasqui"
#define PROV_PREFIX "chasqui.config.v1 "
#define PROVISIONING_LINE_CAPACITY 8192

#define NET_CONNECTED (1 << 0)
#define NET_FAILED (1 << 1)

static EventGroupHandle_t net_events;
static esp_timer_handle_t reconnect_timer;
static bool usj_ready; // usb_serial_jtag driver installed
static TaskHandle_t receiver_task;
static atomic_bool stop_requested;
static atomic_bool receiver_stopped;

static void reply(const char *line) {
    printf("%s\n", line);
    fflush(stdout);
    ESP_LOGI(TAG, "serial response sent");
}

// ── NVS ──────────────────────────────────────────────────────────────────────
static void nvs_ensure_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }
}

// Quiet on the empty-namespace case (NOT_FOUND) — that is the normal
// unprovisioned path, handled by the sdkconfig fallback in the caller.
static bool nvs_read_str(const char *key, char *out, size_t out_size) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = out_size;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return err == ESP_OK && len > 1; // len includes the NUL
}

// ── WiFi creds: NVS only. No compiled fallback — the factory binary must carry
//    NO credentials; an unprovisioned unit waits for the serial config. ────────
static bool load_wifi_creds(char *ssid, size_t ssid_sz, char *pass, size_t pass_sz) {
    if (!nvs_read_str("wifi_ssid", ssid, ssid_sz)) {
        ESP_LOGW(TAG, "unprovisioned: no WiFi in NVS — send %s{json} over serial", PROV_PREFIX);
        return false;
    }
    if (!nvs_read_str("wifi_pass", pass, pass_sz)) pass[0] = '\0';
    ESP_LOGI(TAG, "wifi creds from NVS: ssid=%s", ssid);
    return ssid[0] != '\0';
}

// Token-server URL, provisioned (token.zig reads it here). NVS only, no default.
bool chasqui_get_token_url(char *out, size_t out_size) {
    return nvs_read_str("token_url", out, out_size);
}

// ── Runtime config, provisioned (config.zig::load reads these at boot). Missing
//    key → the supplied default, so an unprovisioned unit keeps config.zig's. ──
bool chasqui_cfg_get_bool(const char *key, bool def) {
    nvs_ensure_init(); // may run before net_connect; nvs_flash_init is idempotent
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return def;
    uint8_t v;
    esp_err_t err = nvs_get_u8(h, key, &v);
    nvs_close(h);
    return err == ESP_OK ? (v != 0) : def;
}

int32_t chasqui_cfg_get_i32(const char *key, int32_t def) {
    nvs_ensure_init();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return def;
    int32_t v;
    esp_err_t err = nvs_get_i32(h, key, &v);
    nvs_close(h);
    return err == ESP_OK ? v : def;
}

// ── Station bring-up (mirrors livekit_example_net.c, creds from load above) ──
#define CONNECT_FAILED_REASON (-1)

static int64_t offline_since_us;
static uint32_t offline_attempts;
static int last_offline_reason;

static void note_offline(int reason) {
    if (offline_since_us == 0) offline_since_us = esp_timer_get_time();
    offline_attempts++;
    last_offline_reason = reason;
}

static void report_back_online(void) {
    if (offline_since_us == 0) return;
    ESP_LOGW(TAG, "Back online after %lld s offline (%lu failed attempts, last reason=%d)",
             (long long)((esp_timer_get_time() - offline_since_us) / 1000000),
             (unsigned long)offline_attempts, last_offline_reason);
    offline_since_us = 0;
    offline_attempts = 0;
}

static void ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base; (void)id;
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
    ESP_LOGI(TAG, "Connected: ip=" IPSTR ", gw=" IPSTR,
             IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.gw));
    report_back_online();
    chasqui_wifi_got_ip();
    xEventGroupSetBits(net_events, NET_CONNECTED);
}

static void schedule_next_attempt(int reason) {
    note_offline(reason);
    const int32_t pause_ms = chasqui_wifi_next_attempt_ms();
    if (pause_ms < 0) {
        ESP_LOGE(TAG, "Unable to establish connection (reason=%d)", reason);
        xEventGroupSetBits(net_events, NET_FAILED);
        return;
    }
    ESP_LOGI(TAG, "No WiFi (reason=%d): retry in %ld ms", reason, (long)pause_ms);
    esp_timer_stop(reconnect_timer);
    const esp_err_t err = esp_timer_start_once(reconnect_timer, (uint64_t)pause_ms * 1000);
    if (err != ESP_OK) ESP_LOGE(TAG, "reconnect timer: %s — WiFi retries stopped", esp_err_to_name(err));
}

// A connect that fails up front raises no STA_DISCONNECTED, so it must count as an attempt.
static void connect_or_schedule(void) {
    const esp_err_t err = esp_wifi_connect();
    if (err == ESP_OK) return;
    ESP_LOGE(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
    schedule_next_attempt(CONNECT_FAILED_REASON);
}

static void reconnect(void *arg) {
    (void)arg;
    connect_or_schedule();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base;
    switch (id) {
    case WIFI_EVENT_STA_START:
        connect_or_schedule();
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        schedule_next_attempt(((const wifi_event_sta_disconnected_t *)data)->reason);
        break;
    default:
        break;
    }
}

// Returns true once an IP is obtained.
bool chasqui_net_connect(void) {
    nvs_ensure_init(); // MUST precede load_wifi_creds — it reads provisioned NVS

    char ssid[33] = {0};
    char pass[65] = {0};
    if (!load_wifi_creds(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGE(TAG, "no WiFi ssid (unprovisioned) — send chasqui.config.v1 over serial");
        return false;
    }

    if (!net_events) net_events = xEventGroupCreate();
    const esp_timer_create_args_t reconnect_args = {.callback = reconnect, .name = "wifi_reconnect"};
    ESP_ERROR_CHECK(esp_timer_create(&reconnect_args, &reconnect_timer));
    chasqui_wifi_begin();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &ip_event_handler, NULL));

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits;
    do {
        bits = xEventGroupWaitBits(net_events, NET_CONNECTED | NET_FAILED, pdFALSE, pdFALSE, portMAX_DELAY);
    } while (!(bits & (NET_CONNECTED | NET_FAILED)));
    return (bits & NET_CONNECTED) != 0;
}

// ── Provisioning receiver ────────────────────────────────────────────────────
static bool store_cfg_bool(nvs_handle_t h, const char *key, const cJSON *item) {
    return !cJSON_IsBool(item) || nvs_set_u8(h, key, cJSON_IsTrue(item) ? 1 : 0) == ESP_OK;
}

// A string field that is present and empty ERASES the key (that is how "forget"
// clears the endpoint and the credential); absent keeps the stored value.
static bool store_str_or_erase(nvs_handle_t h, const char *key, const cJSON *item) {
    if (!cJSON_IsString(item)) return true;
    if (item->valuestring[0]) return nvs_set_str(h, key, item->valuestring) == ESP_OK;
    esp_err_t err = nvs_erase_key(h, key);
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
}

// The WiFi block is optional: absent values retain the existing network.
static bool store_wifi_block(nvs_handle_t h, const cJSON *wifi) {
    if (!cJSON_IsObject(wifi)) return true;
    const cJSON *ssid = cJSON_GetObjectItem(wifi, "ssid");
    const cJSON *pass = cJSON_GetObjectItem(wifi, "password");
    if (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0') return false;
    if (nvs_set_str(h, "wifi_ssid", ssid->valuestring) != ESP_OK) return false;
    if (cJSON_IsString(pass) && nvs_set_str(h, "wifi_pass", pass->valuestring) != ESP_OK) return false;
    return true;
}

bool chasqui_provisioning_store_config(cJSON *root) {
    nvs_ensure_init(); // the receiver can run before net_connect inits NVS
    nvs_handle_t h;
    esp_err_t oe = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (oe != ESP_OK) { ESP_LOGE(TAG, "store: open=%s", esp_err_to_name(oe)); return false; }
    bool ok = store_wifi_block(h, cJSON_GetObjectItem(root, "wifi"));
    // Historical NVS key retained; its value is now the complete session URL.
    cJSON *lk = cJSON_GetObjectItem(root, "livekit");
    if (ok && lk) {
        ok = store_str_or_erase(h, "token_url", cJSON_GetObjectItem(lk, "tokenServerUrl")) &&
             store_cfg_bool(h, "insecure_http", cJSON_GetObjectItem(lk, "allowInsecureHttp"));
    }
    cJSON *device = cJSON_GetObjectItem(root, "device");
    const cJSON *secret = cJSON_IsObject(device) ? cJSON_GetObjectItem(device, "secret") : NULL;
    if (ok) ok = store_str_or_erase(h, "dev_secret", secret);
    // Spoken reminders (announce.c): broker, device MQTT token, announce topic.
    cJSON *ann = cJSON_GetObjectItem(root, "announce");
    if (ok && ann) {
        ok = store_str_or_erase(h, "ann_mqtt_url", cJSON_GetObjectItem(ann, "mqttUrl")) &&
             store_str_or_erase(h, "ann_mqtt_tok", cJSON_GetObjectItem(ann, "mqttToken")) &&
             store_str_or_erase(h, "ann_topic", cJSON_GetObjectItem(ann, "topic"));
    }
    // Session timing (session_core / session_reducer read these through config.zig).
    cJSON *sess = cJSON_GetObjectItem(root, "session");
    if (ok && cJSON_IsObject(sess)) {
        cJSON *sil = cJSON_GetObjectItem(sess, "silenceTimeoutMs");
        if (cJSON_IsNumber(sil) && sil->valueint >= 5000) nvs_set_i32(h, "silence_ms", (int32_t)sil->valueint);
        cJSON *vl = cJSON_GetObjectItem(sess, "voiceLevel");
        if (cJSON_IsNumber(vl) && vl->valueint > 0) nvs_set_i32(h, "voice_lvl", (int32_t)vl->valueint);
    }
    // Optional telemetry: UDP syslog receiver for the device's logs (the firmware
    // ships ESP_LOG here since nothing reads its serial in prod). syslog_sink.c
    // reads these at boot; absent ⇒ the sink stays off.
    cJSON *tel = cJSON_GetObjectItem(root, "telemetry");
    if (ok && cJSON_IsObject(tel)) {
        cJSON *sip = cJSON_GetObjectItem(tel, "syslogIp");
        if (cJSON_IsString(sip)) nvs_set_str(h, "syslog_ip", sip->valuestring);
        cJSON *sport = cJSON_GetObjectItem(tel, "syslogPort");
        if (cJSON_IsNumber(sport)) nvs_set_i32(h, "syslog_port", (int32_t)sport->valueint);
    }
    // Operating mode + audio behaviour (config.zig::load reads these at boot).
    cJSON *mode = cJSON_GetObjectItem(root, "mode");
    if (ok && cJSON_IsString(mode)) nvs_set_str(h, "mode", mode->valuestring);
    cJSON *audio = cJSON_GetObjectItem(root, "audio");
    if (ok && cJSON_IsObject(audio)) {
        store_cfg_bool(h, "full_duplex", cJSON_GetObjectItem(audio, "fullDuplex"));
        store_cfg_bool(h, "fixed_beam", cJSON_GetObjectItem(audio, "fixedBeam"));
        cJSON *az = cJSON_GetObjectItem(audio, "fixedBeamAzimuthDeg");
        if (cJSON_IsNumber(az)) {
            double d = az->valuedouble;
            nvs_set_i32(h, "beam_az", (int32_t)(d < 0 ? d - 0.5 : d + 0.5));
        }
    }
    // Profiles: named capability bundles (profiles.c reads these at boot). The
    // array is stored as its raw JSON; activeProfile selects one by name.
    cJSON *profs = cJSON_GetObjectItem(root, "profiles");
    if (ok && cJSON_IsArray(profs)) {
        char *s = cJSON_PrintUnformatted(profs);
        if (s) {
            ok = strlen(s) < CHASQUI_PROFILES_JSON_CAPACITY && nvs_set_str(h, "profiles", s) == ESP_OK;
            cJSON_free(s);
        } else ok = false;
    }
    cJSON *ap = cJSON_GetObjectItem(root, "activeProfile");
    if (ok && cJSON_IsString(ap)) nvs_set_str(h, "active_prof", ap->valuestring);
    if (ok) ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    ESP_LOGI(TAG, "store: %s", ok ? "ok" : "FAIL");
    return ok;
}

bool chasqui_get_device_secret(char *out, size_t out_size) { return nvs_read_str("dev_secret", out, out_size); }
bool chasqui_get_announce_config(char *url, size_t url_size, char *token, size_t token_size,
                                 char *topic, size_t topic_size) {
    return nvs_read_str("ann_mqtt_url", url, url_size) && nvs_read_str("ann_mqtt_tok", token, token_size) &&
           nvs_read_str("ann_topic", topic, topic_size);
}

// Platform voice credentials are owner-provisioned finite JWTs.
bool chasqui_ensure_device_secret(void) {
    nvs_ensure_init();
    return true;
}

static void handle_line(const char *line) {
    if (strncmp(line, PROV_PREFIX, strlen(PROV_PREFIX)) != 0) return;
    char why[32];
    bool ok = chasqui_provisioning_apply(line + strlen(PROV_PREFIX), why, sizeof(why));
    if (!ok) {
        char msg[64];
        snprintf(msg, sizeof(msg), "chasqui.config.err %s", why);
        reply(msg);
        return;
    }

    reply("chasqui.config.ok");
    vTaskDelay(pdMS_TO_TICKS(300)); // let the reply drain before the reset
    esp_restart();
}

static void provisioning_task(void *arg) {
    char *line = arg; // bounded PSRAM storage; never consumes internal static RAM
    size_t pos = 0;
    bool dropping = false;
    while (!atomic_load_explicit(&stop_requested, memory_order_acquire)) {
        uint8_t byte;
        if (usb_serial_jtag_read_bytes(&byte, 1, pdMS_TO_TICKS(200)) != 1) continue;
        if (byte == '\n' || byte == '\r') {
            line[pos] = '\0';
            if (!dropping && pos > 0) handle_line(line);
            pos = 0;
            dropping = false;
        } else if (!dropping && pos < PROVISIONING_LINE_CAPACITY - 1) {
            line[pos++] = (char)byte;
        } else {
            dropping = true; // discard the entire overlong command until newline
        }
    }
    heap_caps_free(line);
    // No more driver calls after this acknowledgement. The boot task can now
    // delete us safely, reclaim our stack immediately and uninstall the driver.
    atomic_store_explicit(&receiver_stopped, true, memory_order_release);
    for (;;) vTaskSuspend(NULL);
}

// Boot-window only. Keep the full RX capacity transient to avoid depending on
// unmeasured serial-consumer throughput while board/XVF initialization runs.
void chasqui_provisioning_start(void) {
    if (receiver_task) return;
    char *line = heap_caps_malloc(PROVISIONING_LINE_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!line) { ESP_LOGE(TAG, "no PSRAM for serial provisioning"); return; }
    usb_serial_jtag_driver_config_t cfg = {
        .tx_buffer_size = 256,
        .rx_buffer_size = PROVISIONING_LINE_CAPACITY,
    };
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        heap_caps_free(line);
        ESP_LOGE(TAG, "serial provisioning driver install failed");
        return;
    }
    usj_ready = true;
    atomic_store_explicit(&stop_requested, false, memory_order_release);
    atomic_store_explicit(&receiver_stopped, false, memory_order_release);
    if (xTaskCreate(provisioning_task, "provisioning", 4096, line, 5, &receiver_task) != pdPASS) {
        heap_caps_free(line);
        usb_serial_jtag_driver_uninstall();
        usj_ready = false;
        receiver_task = NULL;
        ESP_LOGE(TAG, "serial provisioning task creation failed");
        return;
    }
    ESP_LOGI(TAG, "provisioning receiver ready (send %s{json})", PROV_PREFIX);
}

// Called on the common boot path immediately before TinyUSB takes the PHY.
// A config.get raced with window expiry is honored by the receiver's hold check.
void chasqui_provisioning_stop(void) {
    if (receiver_task) {
        atomic_store_explicit(&stop_requested, true, memory_order_release);
        while (!atomic_load_explicit(&receiver_stopped, memory_order_acquire)) vTaskDelay(pdMS_TO_TICKS(10));
        // Wait until it has actually suspended on either core, so deletion can
        // reclaim its stack now rather than deferring reclamation to the idle task.
        while (eTaskGetState(receiver_task) != eSuspended) vTaskDelay(pdMS_TO_TICKS(1));
        vTaskDelete(receiver_task);
        receiver_task = NULL;
    }
    if (usj_ready) {
        ESP_ERROR_CHECK(usb_serial_jtag_driver_uninstall());
        usj_ready = false;
    }
    ESP_LOGI(TAG, "provisioning receiver stopped; USB buffers and task released");
}
