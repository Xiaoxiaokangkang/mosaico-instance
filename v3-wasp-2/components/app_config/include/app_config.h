// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];      /* 1..32 bytes plus NUL. */
    char password[65];  /* Empty, 8..63 printable ASCII bytes, or 64 hex digits, plus NUL. */
} app_config_wifi_t;

/* Read saved Vibe Mode Wi-Fi credentials in task context; out must be non-NULL.
 * Returns ESP_OK only for a complete, valid pair; clears out on any failure.
 * The caller owns the snapshot and must clear it after use. */
esp_err_t app_config_load_wifi(app_config_wifi_t *out);

typedef struct {
    char api_key[257];   /* Required; 1..256 printable ASCII bytes plus NUL. */
    char api_base[129];  /* Optional; defaults to https://api.deepseek.com. */
    char model[65];      /* Optional; defaults to deepseek-chat. */
} app_config_llm_t;

/* Read the OpenAI-compatible endpoint from Vibe Mode shared information.
 * Keys: llm_api_key (required), llm_api_base and llm_model (optional).
 * Returns ESP_ERR_NVS_NOT_FOUND when llm_api_key is absent; clears out on
 * every failure. The caller owns the snapshot and must clear it after use. */
esp_err_t app_config_load_llm(app_config_llm_t *out);

#ifdef __cplusplus
}
#endif
