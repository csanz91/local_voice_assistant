// IotCloud MQTT connection: see device_mqtt.h. Message handlers run on the
// esp-mqtt task and only queue work (announce clip ids, OTA requests).
#include "device_mqtt.h"
#include "announce.h"
#include "ota.h"
#include "ota_policy.h"
#include "session_policy.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "mqtt";

#define HEALTH_PERIOD_US (5LL * 60 * 1000 * 1000) // IOTCLOUD_HEALTH_REPORT_PERIOD_MS

// esp-mqtt keeps pointers into its config for the client's lifetime.
static char mqtt_url[256];
static char mqtt_token[1025];
static char announce_topic[201];
static char header[128];      // v1/{location}/{device}/
static char device_id[64];    // MQTT client id, as IotCloud-arduino-lib uses
static char status_topic[160];
static char ota_device_topic[160];
static char ota_model_topic[64];
static esp_mqtt_client_handle_t client;
static atomic_llong connected_since_us; // 0 while disconnected
static unsigned connect_count;

bool chasqui_mqtt_connected(void) { return atomic_load(&connected_since_us) != 0; }
long long chasqui_mqtt_connected_since_us(void) { return atomic_load(&connected_since_us); }

bool chasqui_mqtt_publish(const char *endpoint, const char *payload, int qos, bool retain) {
    if (!client) return false;
    char topic[192];
    const int n = snprintf(topic, sizeof(topic), "%s%s", header, endpoint);
    if (n <= 0 || (size_t)n >= sizeof(topic)) return false;
    // enqueue, not publish: callers include esp_timer and the agent task, which
    // must never block on the network.
    return esp_mqtt_client_enqueue(client, topic, payload, 0, qos, retain, true) >= 0;
}

static void publish_health(void) {
    wifi_ap_record_t ap = {0};
    const int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
    char payload[128];
    snprintf(payload, sizeof(payload), "{\"uptime\":%lld,\"rssi\":%d,\"freeHeap\":%u,\"connects\":%u}",
             (long long)(esp_timer_get_time() / 1000000), rssi,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), connect_count);
    chasqui_mqtt_publish("health", payload, 0, false);
}

static void health_tick(void *arg) {
    (void)arg;
    if (chasqui_mqtt_connected()) publish_health();
}

static void publish_presence(void) {
    chasqui_mqtt_publish("status", "online", 1, true);
    esp_netif_ip_info_t ip = {0};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK) {
        char addr[16];
        snprintf(addr, sizeof(addr), IPSTR, IP2STR(&ip.ip));
        chasqui_mqtt_publish("ip", addr, 0, true);
    }
    chasqui_mqtt_publish("version", esp_app_get_description()->version, 0, true);
    chasqui_mqtt_publish("model", CHASQUI_MODEL, 0, true);
    chasqui_mqtt_publish("lib_version", CHASQUI_LIB_VERSION, 0, true);
    chasqui_mqtt_publish("reboot_reason", iotcloud_reboot_reason((int)esp_reset_reason()), 0, true);
    // On every connect: a small uptime means a reboot, a large one a reconnect.
    publish_health();
}

static bool topic_is(const esp_mqtt_event_handle_t event, const char *topic) {
    return event->topic_len == (int)strlen(topic) && memcmp(event->topic, topic, event->topic_len) == 0;
}

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t event = data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        connect_count++;
        atomic_store(&connected_since_us, esp_timer_get_time() | 1);
        publish_presence();
        if (esp_mqtt_client_subscribe(client, announce_topic, 1) < 0 ||
            esp_mqtt_client_subscribe(client, ota_device_topic, 1) < 0 ||
            esp_mqtt_client_subscribe(client, ota_model_topic, 1) < 0)
            ESP_LOGW(TAG, "subscribe failed");
        else ESP_LOGI(TAG, "connected as %s; listening for announcements and OTA", device_id);
        break;
    case MQTT_EVENT_DISCONNECTED:
        atomic_store(&connected_since_us, 0);
        ESP_LOGW(TAG, "broker disconnected; esp-mqtt reconnects");
        break;
    case MQTT_EVENT_DATA:
        // Only whole messages: both payloads (a clip id, a version) are tiny.
        if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
            ESP_LOGW(TAG, "ignored a fragmented message");
            break;
        }
        if (topic_is(event, announce_topic)) chasqui_announce_handle(event->data, event->data_len);
        else if (topic_is(event, ota_device_topic) || topic_is(event, ota_model_topic))
            chasqui_ota_handle_request(event->data, event->data_len);
        break;
    default:
        break;
    }
}

bool chasqui_mqtt_start(void) {
    if (client) return true;
    if (!chasqui_get_announce_config(mqtt_url, sizeof(mqtt_url), mqtt_token, sizeof(mqtt_token), announce_topic,
                                     sizeof(announce_topic))) {
        ESP_LOGI(TAG, "not provisioned; IotCloud (reminders, OTA) off");
        return false;
    }
    if (!announce_mqtt_url_valid(mqtt_url) || !session_secret_valid(mqtt_token) ||
        !announce_topic_valid(announce_topic) ||
        !iotcloud_header_from_topic(announce_topic, header, sizeof(header), device_id, sizeof(device_id))) {
        ESP_LOGE(TAG, "invalid IotCloud config; reminders and OTA off");
        return false;
    }
    snprintf(status_topic, sizeof(status_topic), "%sstatus", header);
    snprintf(ota_device_topic, sizeof(ota_device_topic), "%sota/update", header);
    snprintf(ota_model_topic, sizeof(ota_model_topic), "v1/ota/update/%s", CHASQUI_MODEL);

    const esp_mqtt_client_config_t config = {
        .broker.address.uri = mqtt_url,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach, // mqtts only
        .credentials.username = mqtt_token, // EMQX: the JWT is the username
        .credentials.authentication.password = "_",
        .credentials.client_id = device_id,
        .session.keepalive = 60,
        .session.last_will = {.topic = status_topic, .msg = "offline", .qos = 1, .retain = 1},
        .network.reconnect_timeout_ms = 10000,
        // Internal RAM is scarce (TLS/WiFi DMA): small task stack and buffers.
        .task.stack_size = 4096,
        .buffer.size = 512,
        .buffer.out_size = 512,
    };
    client = esp_mqtt_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "mqtt client init failed");
        return false;
    }
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, on_mqtt_event, NULL);
    if (esp_mqtt_client_start(client) != ESP_OK) {
        ESP_LOGE(TAG, "mqtt client start failed");
        esp_mqtt_client_destroy(client);
        client = NULL;
        return false;
    }
    static esp_timer_handle_t health_timer;
    const esp_timer_create_args_t timer = {.callback = health_tick, .name = "mqtt_health"};
    if (esp_timer_create(&timer, &health_timer) == ESP_OK) esp_timer_start_periodic(health_timer, HEALTH_PERIOD_US);
    return true;
}
