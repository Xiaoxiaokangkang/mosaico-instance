// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Ambient light on the interaction board inserted in the right slot.
 *
 * The board is opened lazily, so a board inserted after boot still works as
 * long as the pet has not been restarted. All calls are serialized and may be
 * made from any task. */

/** Try to open the interaction board in the right slot. Failure is non-fatal:
 * the pet UI stays usable and the next light command retries discovery.
 * Returns ESP_OK or the driver error (ESP_ERR_NOT_FOUND / ESP_ERR_TIMEOUT when
 * no board answers). */
esp_err_t app_led_init(void);

/** Light up or extinguish the first LED (index 0) in warm white.
 * The other five LEDs are left untouched. Returns ESP_OK, or the open or LED
 * transfer error; the board stays open for the next command. */
esp_err_t app_led_set_first(bool on);

#ifdef __cplusplus
}
#endif
