#pragma once
// Spoken reminders from IoTCloud. An `announce` automation action publishes a
// clip id (32 hex characters, non-retained) on the provisioned topic
// v1/{location}/{device}/{sensor}/aux/announce. The device downloads the clip
// from the API next to its session endpoint (device-announcements/{id}) with
// its voice credential, and plays it while idle: raw PCM, 48 kHz mono s16le.
#include <stdbool.h>
#include <stddef.h>
#include "driver/i2s_types.h"

bool sebastian_get_announce_config(char *url, size_t url_size, char *token, size_t token_size,
                                   char *topic, size_t topic_size);
// Connect to the broker and subscribe. No-op (false) when unprovisioned.
bool sebastian_announce_start(void);
// Call from the idle loop: plays the oldest queued announcement, if any. Blocks for
// the download and the clip's length. True if something was played.
bool sebastian_announce_poll(i2s_chan_handle_t tx);
// Re-enable the TX I2S channel if a prior av_render_reset() closed it.
bool sebastian_speaker_ensure_enabled(i2s_chan_handle_t tx);
