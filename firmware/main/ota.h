#pragma once
// Firmware updates over the IotCloud OTA protocol (as IotCloud-arduino-lib's
// src/ota.cpp): a version arrives on v1/{loc}/{dev}/ota/update (retained,
// staged rollouts) or v1/ota/update/{model} (model-wide); the image is
// downloaded from https://ota.iotcloud.es/{model}/{version} with the server's
// self-signed certificate pinned, and results go to v1/{loc}/{dev}/ota/status.
//
// A new image boots pending verification (bootloader rollback). It is confirmed
// once the boot is healthy (BOOT OK) and MQTT has stayed up for a minute; if
// that hasn't happened 10 minutes after boot, or it resets first, the
// bootloader goes back to the previous image.
#include <stdbool.h>

// First thing at boot: starts the confirmation/rollback timer for a new image.
void chasqui_ota_boot(void);
// Logs the running version and slot, and any slot it rolled back from. Again
// once syslog is up: chasqui_ota_boot() logs before the network exists.
void chasqui_ota_log_running(void);
// The boot reached BOOT OK (XVF, codecs, audio, wake word model).
void chasqui_ota_note_healthy(void);
// A voice session is running: a rollback waits until it ends.
void chasqui_ota_set_session_active(bool active);
// MQTT task: an update request payload (a version; empty = request cleared).
void chasqui_ota_handle_request(const char *data, int len);
// Idle loop: true when a newer version is waiting and can be installed now.
// Requests that need no download (same version, older, already rolled back)
// are answered here.
bool chasqui_ota_ready(void);
// Idle loop, wake detection stopped: download and install. Restarts on
// success; returns (after reporting the failure) otherwise.
void chasqui_ota_run(void);
