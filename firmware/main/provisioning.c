// Serial provisioning + NVS-backed WiFi for the web installer (docs/installer).
//
// The web installer flashes a factory image and then sends one line over Web
// Serial:  "sebastian.config.v1 {json}\n". This receiver stores the WiFi creds
// in NVS and restarts; on the next boot sebastian_net_connect() uses them. If
// NVS credentials are configured locally; factory images contain no secrets.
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
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "bootloader_random.h"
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

void sebastian_wifi_begin(bool trial);
void sebastian_wifi_got_ip(void);
int32_t sebastian_wifi_next_attempt_ms(void);

#define NVS_NS "sebastian"
#define PROV_PREFIX "sebastian.config.v1 "
#define PROV_SCHEMA SEBASTIAN_PROVISIONING_SCHEMA
#define PROFILE_PREFIX "sebastian.profile.set "
#define GET_CMD "sebastian.config.get"
#define DUMP_PREFIX "sebastian.config.dump "
// A config.get keeps the USB-serial window open this long so the installer can
// show the stored config, let the operator edit it and send it back on the same
// port (see app.zig: the window normally closes 5 s after boot).
#define HOLD_AFTER_GET_MS (120U * 1000U)
#define PROVISIONING_LINE_CAPACITY 8192

#define NET_CONNECTED (1 << 0)
#define NET_FAILED (1 << 1)

static EventGroupHandle_t net_events;
static esp_timer_handle_t reconnect_timer;
static bool usj_ready; // usb_serial_jtag driver installed (also used for replies)
static atomic_uint_least32_t hold_until_ms;
static TaskHandle_t receiver_task;
static atomic_bool stop_requested;
static atomic_bool receiver_stopped;

bool sebastian_provisioning_hold(void) {
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    return (int32_t)(atomic_load_explicit(&hold_until_ms, memory_order_acquire) - now) > 0;
}

// ── Replies go out through stdout, i.e. the console — whose secondary output is
//    the USB-Serial-JTAG the installer listens on. Writing through the driver
//    (usb_serial_jtag_write_bytes) never reached the host on this board while the
//    console's polling writer owns the same FIFO; stdout is what demonstrably
//    arrives (2026-09-18). The log echo is truncated: the dump is ~300 bytes.
static void reply(const char *line) {
    printf("%s\n", line);
    fflush(stdout);
    // Config dumps contain the device credential: never duplicate into ESP logs.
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
bool sebastian_get_token_url(char *out, size_t out_size) {
    return nvs_read_str("token_url", out, out_size);
}

// ── Runtime config, provisioned (config.zig::load reads these at boot). Missing
//    key → the supplied default, so an unprovisioned unit keeps config.zig's. ──
bool sebastian_cfg_get_bool(const char *key, bool def) {
    nvs_ensure_init(); // may run before net_connect; nvs_flash_init is idempotent
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return def;
    uint8_t v;
    esp_err_t err = nvs_get_u8(h, key, &v);
    nvs_close(h);
    return err == ESP_OK ? (v != 0) : def;
}

int32_t sebastian_cfg_get_i32(const char *key, int32_t def) {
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
    sebastian_wifi_got_ip();
    xEventGroupSetBits(net_events, NET_CONNECTED);
}

static void schedule_next_attempt(int reason) {
    note_offline(reason);
    const int32_t pause_ms = sebastian_wifi_next_attempt_ms();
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

// Settle any pending WiFi trial left by older firmware without erasing NVS.
// New local USB updates are final; no network config writer remains.
#define WIFI_TRIAL_MS (120 * 1000)

static bool wifi_trial_pending(void) {
    return sebastian_cfg_get_bool("wifi_trial", false);
}

static void wifi_trial_settle(bool success) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (!success) {
        char ssid[33] = {0}, pass[65] = {0};
        size_t sl = sizeof(ssid), pl = sizeof(pass);
        if (nvs_get_str(h, "wifi_prev_ssid", ssid, &sl) == ESP_OK && ssid[0]) {
            nvs_set_str(h, "wifi_ssid", ssid);
            if (nvs_get_str(h, "wifi_prev_pass", pass, &pl) == ESP_OK) nvs_set_str(h, "wifi_pass", pass);
            else nvs_erase_key(h, "wifi_pass");
            ESP_LOGW(TAG, "wifi trial failed — restored previous network %s", ssid);
        }
        nvs_set_str(h, "last_err", "wifi-rollback");
    }
    nvs_erase_key(h, "wifi_prev_ssid");
    nvs_erase_key(h, "wifi_prev_pass");
    nvs_erase_key(h, "wifi_trial");
    nvs_commit(h);
    nvs_close(h);
}

// Returns true once an IP is obtained. Blocks like lk_example_network_connect.
bool sebastian_net_connect(void) {
    nvs_ensure_init(); // MUST precede load_wifi_creds — it reads provisioned NVS

    char ssid[33] = {0};
    char pass[65] = {0};
    if (!load_wifi_creds(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGE(TAG, "no WiFi ssid (unprovisioned) — send sebastian.config.v1 over serial");
        return false;
    }
    const bool trial = wifi_trial_pending();
    if (trial) ESP_LOGW(TAG, "wifi trial: %s must obtain an IP within %d s or the previous network is restored", ssid, WIFI_TRIAL_MS / 1000);

    if (!net_events) net_events = xEventGroupCreate();
    const esp_timer_create_args_t reconnect_args = {.callback = reconnect, .name = "wifi_reconnect"};
    ESP_ERROR_CHECK(esp_timer_create(&reconnect_args, &reconnect_timer));
    sebastian_wifi_begin(trial);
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
        bits = xEventGroupWaitBits(net_events, NET_CONNECTED | NET_FAILED, pdFALSE, pdFALSE,
                                   trial ? pdMS_TO_TICKS(WIFI_TRIAL_MS) : portMAX_DELAY);
        if (trial && !(bits & (NET_CONNECTED | NET_FAILED))) bits |= NET_FAILED; // trial timeout
    } while (!(bits & (NET_CONNECTED | NET_FAILED)));
    const bool connected = (bits & NET_CONNECTED) != 0;
    if (trial) {
        wifi_trial_settle(connected);
        if (!connected) {
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
    }
    return connected;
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

// Set by the serial receiver around its own store: a USB provisioning is done
// with the unit in hand, so a WiFi change there is final (no trial/rollback).
static bool usj_ready_for_serial_provisioning;

// The WiFi block is optional: absent values retain the existing network.
static bool store_wifi_block(nvs_handle_t h, const cJSON *wifi) {
    if (!cJSON_IsObject(wifi)) return true;
    const cJSON *ssid = cJSON_GetObjectItem(wifi, "ssid");
    const cJSON *pass = cJSON_GetObjectItem(wifi, "password");
    if (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0') return false;

    char cur_ssid[33] = {0}, cur_pass[65] = {0};
    size_t sl = sizeof(cur_ssid), pl = sizeof(cur_pass);
    const bool had = nvs_get_str(h, "wifi_ssid", cur_ssid, &sl) == ESP_OK && cur_ssid[0];
    if (nvs_get_str(h, "wifi_pass", cur_pass, &pl) != ESP_OK) cur_pass[0] = '\0';
    const bool changes = !had || strcmp(cur_ssid, ssid->valuestring) != 0 ||
                         (cJSON_IsString(pass) && strcmp(cur_pass, pass->valuestring) != 0);
    if (had && changes && !usj_ready_for_serial_provisioning) {
        nvs_set_str(h, "wifi_prev_ssid", cur_ssid);
        nvs_set_str(h, "wifi_prev_pass", cur_pass);
        nvs_set_u8(h, "wifi_trial", 1);
    }
    if (nvs_set_str(h, "wifi_ssid", ssid->valuestring) != ESP_OK) return false;
    if (cJSON_IsString(pass) && nvs_set_str(h, "wifi_pass", pass->valuestring) != ESP_OK) return false;
    return true;
}

bool sebastian_provisioning_store_config(cJSON *root) {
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
    // Import old USB provisioning files without retaining any organization authority.
    cJSON *legacy = cJSON_GetObjectItem(root, "adoption");
    const cJSON *secret = cJSON_IsObject(device) ? cJSON_GetObjectItem(device, "secret") :
        cJSON_GetObjectItem(legacy, "deviceSecret");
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
    // Operating mode + audio behaviour (config.zig::load reads these at boot). All
    // optional: absent keys keep config.zig's compiled defaults. mic_channel and
    // session timing stay compile-time, so they are intentionally not stored here.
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
            ok = strlen(s) < SEBASTIAN_PROFILES_JSON_CAPACITY && nvs_set_str(h, "profiles", s) == ESP_OK;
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

bool sebastian_get_device_secret(char *out, size_t out_size) { return nvs_read_str("dev_secret", out, out_size); }
bool sebastian_get_announce_config(char *url, size_t url_size, char *token, size_t token_size,
                                   char *topic, size_t topic_size) {
    return nvs_read_str("ann_mqtt_url", url, url_size) && nvs_read_str("ann_mqtt_tok", token, token_size) &&
           nvs_read_str("ann_topic", topic, topic_size);
}

// Platform voice credentials are owner-provisioned finite JWTs. Boot remains
// available without one (USB/setup); random local strings cannot authenticate.
bool sebastian_ensure_device_secret(void) {
    nvs_ensure_init();
    return true;
}

// Lightweight profile switch — no WiFi payload required, so an already
// provisioned unit can change personality with one serial line:
//   sebastian.profile.set {"name":"micro-usb"}
static void handle_profile_set(const char *json) {
    cJSON *root = cJSON_Parse(json);
    const cJSON *name = root ? cJSON_GetObjectItem(root, "name") : NULL;
    bool ok = cJSON_IsString(name) && sebastian_profiles_set_active(name->valuestring);
    cJSON_Delete(root);
    if (!ok) {
        reply("sebastian.profile.err");
        return;
    }
    reply("sebastian.profile.ok");
    vTaskDelay(pdMS_TO_TICKS(300)); // let the reply drain before the reset
    esp_restart();
}

// Read back what is stored in NVS, in the sebastian.config.v1 shape the installer
// edits, so an already provisioned unit can be re-provisioned without retyping
// everything. Only keys present in NVS are emitted (the installer merges them
// over its defaults). The WiFi password never leaves the device: `passwordSet`
// tells the installer there is one, and a config without `wifi.password` keeps it.
static void dump_str(nvs_handle_t h, cJSON *obj, const char *json_key, const char *nvs_key) {
    char buf[256];
    size_t len = sizeof(buf);
    if (nvs_get_str(h, nvs_key, buf, &len) == ESP_OK) cJSON_AddStringToObject(obj, json_key, buf);
}

static void dump_bool(nvs_handle_t h, cJSON *obj, const char *json_key, const char *nvs_key) {
    uint8_t v;
    if (nvs_get_u8(h, nvs_key, &v) == ESP_OK) cJSON_AddBoolToObject(obj, json_key, v != 0);
}

static void dump_i32(nvs_handle_t h, cJSON *obj, const char *json_key, const char *nvs_key) {
    int32_t v;
    if (nvs_get_i32(h, nvs_key, &v) == ESP_OK) cJSON_AddNumberToObject(obj, json_key, v);
}

// Physical USB readback only; includes the credential for operator pairing.
static cJSON *config_dump(void) {
    nvs_ensure_init();
    nvs_handle_t h;
    esp_err_t oe = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (oe != ESP_OK && oe != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "dump: open=%s", esp_err_to_name(oe));
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "schema", PROV_SCHEMA);
    cJSON_AddBoolToObject(root, "provisioned", false);
    cJSON *device = cJSON_AddObjectToObject(root, "device");
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        char id[13];
        snprintf(id, sizeof(id), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        cJSON_AddStringToObject(device, "id", id);
    }
    if (oe == ESP_OK) {
        cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
        dump_str(h, wifi, "ssid", "wifi_ssid");
        char pass[65];
        size_t plen = sizeof(pass);
        bool has_pass = nvs_get_str(h, "wifi_pass", pass, &plen) == ESP_OK && plen > 1;
        cJSON_AddBoolToObject(wifi, "passwordSet", has_pass);
        cJSON_ReplaceItemInObject(root, "provisioned", cJSON_CreateBool(cJSON_HasObjectItem(wifi, "ssid")));

        cJSON *lk = cJSON_AddObjectToObject(root, "livekit");
        dump_str(h, lk, "tokenServerUrl", "token_url");
        dump_bool(h, lk, "allowInsecureHttp", "insecure_http");

        // The MQTT token is a credential: report only whether it is set.
        cJSON *ann = cJSON_AddObjectToObject(root, "announce");
        dump_str(h, ann, "mqttUrl", "ann_mqtt_url");
        dump_str(h, ann, "topic", "ann_topic");
        size_t tlen = 0;
        cJSON_AddBoolToObject(ann, "mqttTokenSet", nvs_get_str(h, "ann_mqtt_tok", NULL, &tlen) == ESP_OK && tlen > 1);

        cJSON *tel = cJSON_AddObjectToObject(root, "telemetry");
        dump_str(h, tel, "syslogIp", "syslog_ip");
        dump_i32(h, tel, "syslogPort", "syslog_port");

        dump_str(h, root, "mode", "mode");
        cJSON *audio = cJSON_AddObjectToObject(root, "audio");
        dump_bool(h, audio, "fullDuplex", "full_duplex");
        dump_bool(h, audio, "fixedBeam", "fixed_beam");
        dump_i32(h, audio, "fixedBeamAzimuthDeg", "beam_az");

        // Keep profile JSON on the heap to bound provisioning task stack use.
        size_t len = 0;
        if (nvs_get_str(h, "profiles", NULL, &len) == ESP_OK && len > 0) {
            char *profs = malloc(len);
            if (profs && nvs_get_str(h, "profiles", profs, &len) == ESP_OK) {
                cJSON *arr = cJSON_Parse(profs);
                if (arr) cJSON_AddItemToObject(root, "profiles", arr);
            }
            free(profs);
        }
        dump_str(h, root, "activeProfile", "active_prof");

        cJSON *ad = device;
        char sec[1025];
        size_t slen = sizeof(sec);
        // The unit is in hand (USB): its own secret is readable here, so an
        // operator who lost it does not have to regenerate.
        const bool has_dev = nvs_get_str(h, "dev_secret", sec, &slen) == ESP_OK && slen > 1;
        if (has_dev) cJSON_AddStringToObject(ad, "secret", sec);
        cJSON_AddBoolToObject(ad, "secretSet", has_dev);
        cJSON *sess = cJSON_AddObjectToObject(root, "session");
        dump_i32(h, sess, "silenceTimeoutMs", "silence_ms");
        dump_i32(h, sess, "voiceLevel", "voice_lvl");
        nvs_close(h);
    }
    return root;
}

static void handle_config_get(void) {
    atomic_store_explicit(&hold_until_ms, (uint32_t)(esp_timer_get_time() / 1000) + HOLD_AFTER_GET_MS, memory_order_release);
    cJSON *root = config_dump();
    if (!root) { reply("sebastian.config.err nvs_open"); return; }
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) { reply("sebastian.config.err oom"); return; }
    size_t n = strlen(DUMP_PREFIX) + strlen(s) + 1;
    char *line = malloc(n);
    if (line) {
        snprintf(line, n, "%s%s", DUMP_PREFIX, s);
        reply(line);
        free(line);
    } else {
        reply("sebastian.config.err oom");
    }
    cJSON_free(s);
    ESP_LOGI(TAG, "dump sent (%u bytes); USB window held open 120 s", (unsigned)n);
}

static void handle_line(const char *line) {
    if (strcmp(line, GET_CMD) == 0) {
        handle_config_get();
        return;
    }
    if (strncmp(line, PROFILE_PREFIX, strlen(PROFILE_PREFIX)) == 0) {
        handle_profile_set(line + strlen(PROFILE_PREFIX));
        return;
    }
    if (strncmp(line, PROV_PREFIX, strlen(PROV_PREFIX)) != 0) return;
    char why[32];
    usj_ready_for_serial_provisioning = true;
    bool ok = sebastian_provisioning_apply(line + strlen(PROV_PREFIX), why, sizeof(why));
    usj_ready_for_serial_provisioning = false;
    if (!ok) {
        char msg[64];
        snprintf(msg, sizeof(msg), "sebastian.config.err %s", why);
        reply(msg);
        return;
    }

    reply("sebastian.config.ok");
    vTaskDelay(pdMS_TO_TICKS(300)); // let the reply drain before the reset
    esp_restart();
}

static void provisioning_task(void *arg) {
    char *line = arg; // bounded PSRAM storage; never consumes internal static RAM
    size_t pos = 0;
    bool dropping = false;
    while (!atomic_load_explicit(&stop_requested, memory_order_acquire) || sebastian_provisioning_hold()) {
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
void sebastian_provisioning_start(void) {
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
void sebastian_provisioning_stop(void) {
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
