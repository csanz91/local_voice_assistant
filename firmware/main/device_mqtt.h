#pragma once
// The device's one MQTT connection to the IotCloud broker (provisioned
// "announce" block: URL, device token, announce topic). Speaks the IotCloud
// device protocol so IotCloud2 sees Chasqui like any library device:
//   publishes  {header}status (online; LWT offline), ip, version, model,
//              lib_version, reboot_reason (retained) and health (every 5 min)
//   subscribes {announce topic} -> announce.c
//              {header}ota/update (retained, per device) and
//              v1/ota/update/{model} (model-wide) -> ota.c
// where {header} is v1/{location}/{device}/ from the announce topic.
#include <stdbool.h>

// Connect and subscribe. No-op (false) when unprovisioned.
bool chasqui_mqtt_start(void);
bool chasqui_mqtt_connected(void);
// Microseconds (esp_timer) since the current connection came up; 0 when down.
long long chasqui_mqtt_connected_since_us(void);
// Publish on {header}{endpoint}. Safe from any task; queued for the MQTT task.
bool chasqui_mqtt_publish(const char *endpoint, const char *payload, int qos, bool retain);
