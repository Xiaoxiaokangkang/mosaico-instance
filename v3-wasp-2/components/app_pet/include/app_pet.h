// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#include "app_voice.h"
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque desktop-pet controller; ownership and threading contracts: ../README.md. */
typedef struct app_pet *app_pet_handle_t;

/** Value copy for diagnostics; no pointers into private controller state. */
typedef struct {
    uint32_t taps;            /**< Total quick-action taps since boot. */
    esp_gsp_err_t last_error; /**< Most recent setter error, or ESP_GSP_OK. */
} app_pet_snapshot_t;

/** Attach the built-in outline font to a not-yet-started GSP configuration.
 * Must run after ui_bundle_open() and before esp_gsp_esp_lcd_start().
 * Returns ESP_GSP_OK or ESP_GSP_ERR_INVALID_ARG; the blob lives in flash. */
esp_gsp_err_t app_pet_apply_font(esp_gsp_config_t *config);

/** Create the pet controller for ui; the caller owns *out_handle.
 * ui/out_handle must be non-NULL, and ui must outlive the controller.
 * Returns ESP_GSP_OK or a GSP error; clears *out_handle on failure. */
esp_gsp_err_t app_pet_create(esp_gsp_handle_t ui, app_pet_handle_t *out_handle);

/** Copy diagnostics to out_snapshot; both arguments must be non-NULL.
 * Call on the UI loop or after dispatch stops; this is not a cross-thread read.
 * Returns ESP_GSP_OK or ESP_GSP_ERR_INVALID_ARG; output unchanged on error. */
esp_gsp_err_t app_pet_read(app_pet_handle_t handle, app_pet_snapshot_t *out_snapshot);

/** Detach callbacks, release the controller and clear *handle.
 * Quiesce event dispatch first and keep the borrowed ui alive.
 * Returns ESP_GSP_OK or a GSP error; retains the handle if cleanup fails. */
esp_gsp_err_t app_pet_destroy(app_pet_handle_t *handle);

/** Acknowledge the wake word in the reply bubble ("我在，请说命令"). */
void app_pet_notify_wakeup(app_pet_handle_t handle);

/** Run one recognized offline command and echo what was heard.
 * Runs on the voice detection task, so it never blocks. The wake event only
 * updates the bubble. Returns ESP_GSP_OK, or ESP_GSP_ERR_INVALID_ARG when
 * handle is NULL. */
esp_gsp_err_t app_pet_handle_voice_command(app_pet_handle_t handle,
                                           app_voice_event_t event,
                                           const char *heard_utf8);

#ifdef __cplusplus
}
#endif
