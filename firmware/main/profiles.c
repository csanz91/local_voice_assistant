#include "profiles.h"

#include <limits.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "profiles";

#define NVS_NS "chasqui" // same namespace as provisioning.c
#define KEY_PROFILES "profiles"
#define KEY_ACTIVE "active_prof"

static void nvs_ensure_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
}

static bool read_str(const char *key, char *out, size_t out_size) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = out_size;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return err == ESP_OK;
}

static void profile_defaults(chasqui_profile_t *p) {
    memset(p, 0, sizeof(*p));
    p->mode = CHASQUI_PROFILE_MODE_GPT_LIVE;
    p->full_duplex = -1;
    p->fixed_beam = -1;
    p->beam_az = INT32_MIN;
}

static int builtin_profiles(chasqui_profile_t *out, int max) {
    if (max < 1) return 0;
    profile_defaults(&out[0]);
    strlcpy(out[0].name, "agente", sizeof(out[0].name));
    return 1;
}

static void parse_opt_bool(const cJSON *obj, const char *key, int8_t *out) {
    const cJSON *item = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsBool(item)) *out = cJSON_IsTrue(item) ? 1 : 0;
}

static bool parse_profile(const cJSON *obj, chasqui_profile_t *p) {
    const cJSON *name = cJSON_GetObjectItem(obj, "name");
    if (!cJSON_IsString(name) || name->valuestring[0] == '\0') return false;

    profile_defaults(p);
    strlcpy(p->name, name->valuestring, sizeof(p->name));

    const cJSON *mode = cJSON_GetObjectItem(obj, "mode");
    if (cJSON_IsString(mode) && strcmp(mode->valuestring, "agent") == 0) {
        p->mode = CHASQUI_PROFILE_MODE_AGENT;
    } else if (cJSON_IsString(mode) && strcmp(mode->valuestring, "gpt_live") == 0) {
        p->mode = CHASQUI_PROFILE_MODE_GPT_LIVE;
    }
    parse_opt_bool(obj, "fullDuplex", &p->full_duplex);
    parse_opt_bool(obj, "fixedBeam", &p->fixed_beam);
    const cJSON *az = cJSON_GetObjectItem(obj, "beamAzimuthDeg");
    if (cJSON_IsNumber(az)) {
        double d = az->valuedouble;
        p->beam_az = (int32_t)(d < 0 ? d - 0.5 : d + 0.5);
    }
    return true;
}

int chasqui_profiles_load(chasqui_profile_t *out, int max) {
    nvs_ensure_init();

    // Provisioning enforces this same capacity before writing the NVS string.
    static char json[CHASQUI_PROFILES_JSON_CAPACITY];
    if (!read_str(KEY_PROFILES, json, sizeof(json))) return builtin_profiles(out, max);

    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {
        ESP_LOGE(TAG, "profiles key is not a JSON array — using built-ins");
        cJSON_Delete(root);
        return builtin_profiles(out, max);
    }

    int count = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, root) {
        if (count >= max) {
            ESP_LOGW(TAG, "more than %d profiles provisioned — extras ignored", max);
            break;
        }
        if (parse_profile(item, &out[count])) {
            count++;
        } else {
            ESP_LOGW(TAG, "profile entry without name skipped");
        }
    }
    cJSON_Delete(root);

    if (count == 0) return builtin_profiles(out, max);
    return count;
}

int chasqui_profiles_active_index(const chasqui_profile_t *list, int count) {
    char name[CHASQUI_PROFILE_NAME_MAX];
    if (!read_str(KEY_ACTIVE, name, sizeof(name))) return 0;
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i].name, name) == 0) return i;
    }
    ESP_LOGW(TAG, "active profile '%s' not in list — falling back to index 0", name);
    return 0;
}
