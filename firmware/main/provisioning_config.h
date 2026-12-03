#pragma once
#include <stdbool.h>
#include "cJSON.h"
#define CHASQUI_PROVISIONING_SCHEMA "chasqui.config.v1"
// NVS implementation in provisioning.c; called only after complete validation.
bool chasqui_provisioning_store_config(cJSON *root);
