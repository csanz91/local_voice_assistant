// Provisioning profiles: named capability bundles stored in NVS.
//
// A profile selects the conversation transport (agent / gpt_live) plus
// optional overrides of the audio config keys config.zig loads. Unset fields
// (-1 / INT32_MIN) inherit whatever the legacy NVS keys or the compiled defaults
// say.
//
// C shim for the same reason as provisioning.c: NVS + cJSON are far easier
// here than through hand-written Zig bindings. profile.zig binds these.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define CHASQUI_PROFILE_NAME_MAX 24
#define CHASQUI_PROFILES_MAX 6
// Includes the trailing NUL; provisioning must reject larger compact JSON.
#define CHASQUI_PROFILES_JSON_CAPACITY 1024

#define CHASQUI_PROFILE_MODE_AGENT 0
// Direct GPT-Live WebRTC conversation instead of LiveKit.
#define CHASQUI_PROFILE_MODE_GPT_LIVE 2

typedef struct {
    char name[CHASQUI_PROFILE_NAME_MAX];
    uint8_t mode;       // CHASQUI_PROFILE_MODE_*
    int8_t full_duplex; // -1 inherit, 0/1 override config.full_duplex
    int8_t fixed_beam;  // -1 inherit, 0/1 override config.fixed_beam
    int32_t beam_az;    // INT32_MIN inherit, else degrees
} chasqui_profile_t;

// Fill `out` from the NVS `profiles` JSON array; built-in ("agente") when the
// key is absent, unparseable or empty. Returns count.
int chasqui_profiles_load(chasqui_profile_t *out, int max);

// Index of the NVS `active_prof` name inside `list`, or 0 when absent/unmatched.
int chasqui_profiles_active_index(const chasqui_profile_t *list, int count);
