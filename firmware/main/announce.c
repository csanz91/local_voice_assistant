// Spoken reminders: see announce.h. The MQTT callback only queues clip ids;
// downloading and playing happen on the agent task, between wake checks, so
// a reminder never competes with a live session for the speaker.
#include "announce.h"
#include "session_http.h"
#include "session_policy.h"
#include "driver/i2s_common.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "mqtt_client.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "announce";

#define CLIP_ID_LEN 32
#define MAX_CLIP_BYTES (30 * 48000 * 2) // 30 s (300 characters); PSRAM
#define QUEUE_LEN 4 // reminders that fire together on one door opening
#define PLAY_FRAMES 240
#define VOLUME_PERCENT 80 // the device sits right by the door

// esp-mqtt keeps pointers into its config for the client's lifetime.
static char mqtt_url[256];
static char mqtt_token[1025];
static char topic[201];
static esp_mqtt_client_handle_t client;

static portMUX_TYPE pending_lock = portMUX_INITIALIZER_UNLOCKED;
static char pending[QUEUE_LEN][CLIP_ID_LEN + 1];
static unsigned pending_head, pending_count;

static bool clip_id_valid(const char *data, int len) {
    if (len != CLIP_ID_LEN) return false;
    for (int i = 0; i < len; i++)
        if (!((data[i] >= '0' && data[i] <= '9') || (data[i] >= 'a' && data[i] <= 'f'))) return false;
    return true;
}

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    esp_mqtt_event_handle_t event = data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        if (esp_mqtt_client_subscribe(client, topic, 1) < 0) ESP_LOGW(TAG, "subscribe failed");
        else ESP_LOGI(TAG, "listening for announcements");
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "broker disconnected; esp-mqtt reconnects");
        break;
    case MQTT_EVENT_DATA:
        // A clip id fits in one event; anything longer is not ours.
        if (event->topic_len != (int)strlen(topic) || memcmp(event->topic, topic, event->topic_len) != 0 ||
            event->current_data_offset != 0 || !clip_id_valid(event->data, event->data_len)) {
            ESP_LOGW(TAG, "ignored a malformed announcement");
            break;
        }
        portENTER_CRITICAL(&pending_lock);
        const bool queued = pending_count < QUEUE_LEN;
        if (queued) {
            char *slot = pending[(pending_head + pending_count++) % QUEUE_LEN];
            memcpy(slot, event->data, CLIP_ID_LEN);
            slot[CLIP_ID_LEN] = '\0';
        }
        portEXIT_CRITICAL(&pending_lock);
        if (queued) ESP_LOGI(TAG, "announcement queued");
        else ESP_LOGW(TAG, "announcement queue full; dropped");
        break;
    default:
        break;
    }
}

bool sebastian_announce_start(void) {
    if (client) return true;
    if (!sebastian_get_announce_config(mqtt_url, sizeof(mqtt_url), mqtt_token, sizeof(mqtt_token), topic,
                                       sizeof(topic))) {
        ESP_LOGI(TAG, "not provisioned; spoken reminders off");
        return false;
    }
    if (!announce_mqtt_url_valid(mqtt_url) || !session_secret_valid(mqtt_token) || !announce_topic_valid(topic)) {
        ESP_LOGE(TAG, "invalid announce config; spoken reminders off");
        return false;
    }
    const esp_mqtt_client_config_t config = {
        .broker.address.uri = mqtt_url,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach, // mqtts only
        .credentials.username = mqtt_token, // EMQX: the JWT is the username
        .credentials.authentication.password = "_",
        .session.keepalive = 60,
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
    return true;
}

static bool take_pending(char out[CLIP_ID_LEN + 1]) {
    portENTER_CRITICAL(&pending_lock);
    const bool has = pending_count > 0;
    if (has) {
        memcpy(out, pending[pending_head], CLIP_ID_LEN + 1);
        pending_head = (pending_head + 1) % QUEUE_LEN;
        pending_count--;
    }
    portEXIT_CRITICAL(&pending_lock);
    return has;
}

// The clip lives next to the session endpoint: .../device-voice-session ->
// .../device-announcements/{id}.
static bool clip_url(const char *clip, char *out, size_t out_size) {
    static char endpoint[256];
    if (!sebastian_get_token_url(endpoint, sizeof(endpoint))) return false;
    const char *slash = strrchr(endpoint, '/');
    if (!slash) return false;
    const int n = snprintf(out, out_size, "%.*sdevice-announcements/%s", (int)(slash - endpoint + 1), endpoint, clip);
    return n > 0 && (size_t)n < out_size && session_url_valid(out, false, sebastian_cfg_get_bool("insecure_http", false));
}

// Returns a PSRAM buffer the caller frees, or NULL.
static int16_t *download(const char *url, size_t *samples) {
    static char secret[1025];
    static char authorization[1032];
    if (!sebastian_get_device_secret(secret, sizeof(secret)) || !session_secret_valid(secret)) return NULL;
    snprintf(authorization, sizeof(authorization), "Bearer %s", secret);
    const esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 10000,
        .buffer_size_tx = 1088, // 1024-byte bearer plus header name and delimiters
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, // the credential never leaves this origin
    };
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (!http) return NULL;
    uint8_t *pcm = NULL;
    size_t used = 0;
    if (esp_http_client_set_header(http, "Authorization", authorization) != ESP_OK ||
        esp_http_client_open(http, 0) != ESP_OK) goto fail;
    const int64_t length = esp_http_client_fetch_headers(http);
    const int status = esp_http_client_get_status_code(http);
    if (status != 200 || length <= 0 || length > MAX_CLIP_BYTES || length % 2) {
        ESP_LOGW(TAG, "clip download refused: HTTP %d, %lld bytes", status, (long long)length);
        goto fail;
    }
    pcm = heap_caps_malloc((size_t)length, MALLOC_CAP_SPIRAM);
    if (!pcm) goto fail;
    while (used < (size_t)length) {
        const int n = esp_http_client_read(http, (char *)pcm + used, (int)((size_t)length - used));
        if (n <= 0) goto fail;
        used += n;
    }
    esp_http_client_cleanup(http);
    *samples = used / 2;
    return (int16_t *)pcm;
fail:
    heap_caps_free(pcm);
    esp_http_client_cleanup(http);
    return NULL;
}

bool sebastian_speaker_ensure_enabled(i2s_chan_handle_t tx) {
    // End-of-session av_render_reset() -> esp_codec_dev_close() disables i2s_tx;
    // re-enable it here so announcements and wake chimes still play after a voice call.
    i2s_chan_info_t info = {0};
    if (i2s_channel_get_info(tx, &info) != ESP_OK || (!info.is_enabled && i2s_channel_enable(tx) != ESP_OK)) {
        ESP_LOGW(TAG, "speaker channel unavailable");
        return false;
    }
    return true;
}

// The speaker bus is 48 kHz, 32-bit stereo (board.zig): widen each sample,
// scaled to VOLUME_PERCENT, and send it to both slots, as the boot tone probe does.
static void play(i2s_chan_handle_t tx, const int16_t *pcm, size_t samples) {
    if (!sebastian_speaker_ensure_enabled(tx)) return;
    static int32_t frames[PLAY_FRAMES * 2];
    for (size_t at = 0; at < samples; at += PLAY_FRAMES) {
        const size_t count = samples - at < PLAY_FRAMES ? samples - at : PLAY_FRAMES;
        for (size_t i = 0; i < count; i++) frames[2 * i] = frames[2 * i + 1] = (int32_t)pcm[at + i] * (65536 * VOLUME_PERCENT / 100);
        size_t written = 0;
        if (i2s_channel_write(tx, frames, count * 2 * sizeof(int32_t), &written, 1000) != ESP_OK) {
            ESP_LOGW(TAG, "speaker write failed");
            return;
        }
    }
}

bool sebastian_announce_poll(i2s_chan_handle_t tx) {
    char clip[CLIP_ID_LEN + 1];
    if (!client || !take_pending(clip)) return false;
    static char url[320];
    size_t samples = 0;
    int16_t *pcm = clip_url(clip, url, sizeof(url)) ? download(url, &samples) : NULL;
    if (!pcm) {
        ESP_LOGW(TAG, "announcement could not be downloaded");
        return false;
    }
    ESP_LOGI(TAG, "playing announcement (%u ms)", (unsigned)(samples / 48));
    play(tx, pcm, samples);
    heap_caps_free(pcm);
    return true;
}
