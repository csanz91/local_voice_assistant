// IotCloud device protocol and OTA rules shared by device_mqtt.c and ota.c.
// Pure (no IDF): host-tested by tests/ota/ota_policy_test.c. The protocol is
// the one IotCloud-arduino-lib speaks (src/device.cpp, src/ota.cpp), so the
// IotCloud2 gateway and its firmware-release API treat Chasqui like any device.
#pragma once
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Firmware model: the OTA server path (https://ota.iotcloud.es/{model}/{version})
// and the model-wide update topic (v1/ota/update/{model}).
#define CHASQUI_MODEL "CHASQUI"
// The IotCloud library protocol this firmware implements. IotCloud2 only sends
// retained per-device (staged) OTA requests to devices reporting >= 1.3.0.
#define CHASQUI_LIB_VERSION "1.3.0"
// Status/ota-request payloads and versions stay well inside these.
#define OTA_VERSION_MAX 63

// A version is used verbatim in the download URL: 1..63 characters of
// [0-9A-Za-z.+-], so it can't add a path segment, query or host.
static inline bool ota_version_valid(const char *v, size_t len) {
    if (!v || len == 0 || len > OTA_VERSION_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        const char ch = v[i];
        if (!(isalnum((unsigned char)ch) || ch == '.' || ch == '-' || ch == '+')) return false;
    }
    return !(len == 1 && v[0] == '.') && !(len == 2 && v[0] == '.' && v[1] == '.');
}

// Reads "vX.Y.Z" or "X.Y.Z"; anything after the patch number is ignored.
static inline bool ota_parse_version(const char *v, unsigned long parts[3]) {
    if (*v == 'v' || *v == 'V') v++;
    for (int i = 0; i < 3; i++) {
        if (!isdigit((unsigned char)*v)) return false;
        char *end;
        parts[i] = strtoul(v, &end, 10);
        v = end;
        if (i < 2) {
            if (*v != '.') return false;
            v++;
        }
    }
    return true;
}

// 0: same string (nothing to do). -1: older X.Y.Z (refuse with 409).
// 1: newer, a different pre-release suffix of the same X.Y.Z, or unparsable
// (install it: the server is the authority), as IotCloud-arduino-lib does.
static inline int ota_version_compare(const char *requested, const char *current) {
    if (strcmp(requested, current) == 0) return 0;
    unsigned long req[3], cur[3];
    if (!ota_parse_version(requested, req) || !ota_parse_version(current, cur)) return 1;
    for (int i = 0; i < 3; i++)
        if (req[i] != cur[i]) return req[i] > cur[i] ? 1 : -1;
    return 1;
}

// "v1/{location}/{device}/" from the provisioned announce topic
// (v1/{location}/{device}/{sensor}/aux/announce); the device id the MQTT token
// was issued for is the one in this topic, not the board's MAC.
static inline bool iotcloud_header_from_topic(const char *topic, char *out, size_t out_size,
                                              char *device_id, size_t device_id_size) {
    if (!topic || strncmp(topic, "v1/", 3) != 0) return false;
    const char *loc = topic + 3;
    const char *slash = strchr(loc, '/');
    if (!slash || slash == loc) return false;
    const char *dev = slash + 1;
    const char *dev_end = strchr(dev, '/');
    if (!dev_end || dev_end == dev) return false;
    const size_t header_len = (size_t)(dev_end - topic) + 1;
    const size_t dev_len = (size_t)(dev_end - dev);
    if (header_len >= out_size || dev_len >= device_id_size) return false;
    memcpy(out, topic, header_len);
    out[header_len] = '\0';
    memcpy(device_id, dev, dev_len);
    device_id[dev_len] = '\0';
    return true;
}

// {"code":N,"message":"...","requestedVersion":"..."} as the gateway parses it
// (rust-gateway parse_ota_status). The message is escaped; the version was
// validated. False if it doesn't fit.
static inline bool ota_status_json(char *out, size_t out_size, int code, const char *message,
                                   const char *requested_version) {
    char escaped[192];
    size_t n = 0;
    for (const char *p = message ? message : ""; *p && n + 2 < sizeof(escaped); p++) {
        const unsigned char ch = (unsigned char)*p;
        if (ch == '"' || ch == '\\') {
            escaped[n++] = '\\';
            escaped[n++] = (char)ch;
        } else {
            escaped[n++] = ch < 32 ? ' ' : (char)ch;
        }
    }
    escaped[n] = '\0';
    int len;
    if (requested_version && requested_version[0])
        len = snprintf(out, out_size, "{\"code\":%d,\"message\":\"%s\",\"requestedVersion\":\"%s\"}", code, escaped,
                       requested_version);
    else
        len = snprintf(out, out_size, "{\"code\":%d,\"message\":\"%s\"}", code, escaped);
    return len > 0 && (size_t)len < out_size;
}

// esp_reset_reason_t -> the strings IotCloud-arduino-lib publishes on reboot_reason.
static inline const char *iotcloud_reboot_reason(int code) {
    switch (code) {
    case 1: return "Power On";
    case 2: return "External Pin";
    case 3: return "Software Restart";
    case 4: return "Exception/Panic";
    case 5: return "Interrupt Watchdog";
    case 6: return "Task Watchdog";
    case 7: return "Watchdog";
    case 8: return "Deep Sleep Wake";
    case 9: return "Brownout";
    // Beyond IotCloud-arduino-lib's list: resets this board actually sees.
    case 11: return "USB Reset";
    case 12: return "JTAG Reset";
    case 14: return "Power Glitch";
    case 15: return "CPU Lockup";
    default: return "Unknown";
    }
}
