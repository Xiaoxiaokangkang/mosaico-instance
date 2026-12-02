// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_net.h"
#include "esp_gsp.h"
#include "app_pet.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque voice assistant: records a clip, asks the host service, applies the
 *  answer to the pet UI and executes hardware actions. */
typedef struct app_assistant *app_assistant_handle_t;

typedef struct {
    esp_gsp_handle_t ui;   /**< GSP instance, needed to schedule UI updates. */
    app_pet_handle_t pet;  /**< UI target; borrowed, must outlive the assistant. */
    app_net_handle_t net;  /**< Host link; borrowed, must be ready. */
    uint32_t record_ms;    /**< Clip length per tap, e.g. 4000. */
    uint16_t photo_size;   /**< Square photo side in px, e.g. 320 (0 = 320).
                            *   Smaller keeps JPEG encode/decode cheap; GSP
                            *   scales it to the screen. */
} app_assistant_config_t;

/** Claim the camera slot very early (call from app_main before the display and
 *  network come up). Safe to call twice; failure is not fatal. */
esp_err_t app_assistant_camera_preinit(void);

/** Create the worker task and the UI-apply timer. Call after GSP is running and
 *  after app_net_start(). Returns ESP_OK or an allocation/GSP error. */
esp_err_t app_assistant_start(const app_assistant_config_t *config,
                              app_assistant_handle_t *out_handle);

/** Ask for one capture; safe from the GSP dispatch thread (the talk button) and
 *  returns immediately. Ignored while a capture is already in flight. */
void app_assistant_talk(app_assistant_handle_t handle);

/** One-shot hardware self-test: paint the LEDs blue and capture a photo.
 *  Runs on the caller's task; used to verify the action path without voice. */
esp_err_t app_assistant_selftest(app_assistant_handle_t handle);

/** Stop the worker and release the handle; caller must quiesce GSP first. */
esp_err_t app_assistant_stop(app_assistant_handle_t *handle);

#ifdef __cplusplus
}
#endif
