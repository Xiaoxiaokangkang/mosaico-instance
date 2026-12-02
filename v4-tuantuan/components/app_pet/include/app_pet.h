// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque desk-pet UI controller. Ownership and threading: see README.md. */
typedef struct app_pet *app_pet_handle_t;

/** Facial expression of the blob. Each value maps to a pre-drawn variant in
 *  ui/main.json; only visibility changes at runtime, so switching is free. */
typedef enum {
    APP_PET_MOOD_IDLE = 0,   /**< round eyes, small mouth (default) */
    APP_PET_MOOD_HAPPY,      /**< squinting eyes, pleased */
    APP_PET_MOOD_THINKING,   /**< round eyes, flat mouth (waiting on the model) */
    APP_PET_MOOD_SURPRISED,  /**< round eyes, open mouth */
    APP_PET_MOOD_SLEEPY,     /**< half-closed eyes, flat mouth */
} app_pet_mood_t;

/** Called on the GSP dispatch thread when the on-screen talk button is tapped.
 *  Keep it short: hand work to a task, do not block the UI loop. */
typedef void (*app_pet_talk_cb_t)(void *ctx);

/** Create the controller for ui; caller owns *out_handle and ui must outlive it.
 *  Applies the boot-time look (idle mood, greeting bubble) before returning.
 *  Returns ESP_GSP_OK or a GSP error; clears *out_handle on failure. */
esp_gsp_err_t app_pet_create(esp_gsp_handle_t ui, app_pet_handle_t *out_handle);

/** Show a reply in the speech bubble (NULL or empty hides it). Text may contain
 *  glyphs outside the baked charset: GSP falls back to the FreeType blob. */
esp_gsp_err_t app_pet_set_reply(app_pet_handle_t handle, const char *text);

/** Replace the one-line status under the pet ("正在听…", "thinking…"). */
esp_gsp_err_t app_pet_set_status(app_pet_handle_t handle, const char *text);

/** Switch the expression; safe to call repeatedly with the same value. */
esp_gsp_err_t app_pet_set_mood(app_pet_handle_t handle, app_pet_mood_t mood);

/** Called on the GSP dispatch thread when the full-screen photo is tapped. */
typedef void (*app_pet_photo_cb_t)(void *ctx);

/** Register the photo-tap handler (NULL clears it). */
esp_gsp_err_t app_pet_set_photo_handler(app_pet_handle_t handle,
                                        app_pet_photo_cb_t callback, void *ctx);

/** Consume a pending photo tap; call from the GSP dispatch thread (the
 *  pointer observer only raises the request). */
void app_pet_service_photo_dismiss(app_pet_handle_t handle);

/** Show or hide the full-screen photo canvas. */
esp_gsp_err_t app_pet_show_photo(app_pet_handle_t handle, bool visible);

/** Register the talk-button handler (NULL clears it). */
esp_gsp_err_t app_pet_set_talk_handler(app_pet_handle_t handle,
                                       app_pet_talk_cb_t callback, void *ctx);

/** Outline font used by GSP's FreeType fallback for codepoints the baked
 *  bundle does not carry (arbitrary Chinese from the model).
 *  The blob lives in flash for the whole program lifetime; out_size may be
 *  NULL. Returns a pointer valid until reset. */
const void *app_pet_dynamic_font(size_t *out_size);

/** Detach callbacks and release the controller. Quiesce GSP dispatch first and
 *  keep the borrowed ui alive. Retains the handle if cleanup fails. */
esp_gsp_err_t app_pet_destroy(app_pet_handle_t *handle);

#ifdef __cplusplus
}
#endif
