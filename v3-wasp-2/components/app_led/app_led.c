// SPDX-License-Identifier: Apache-2.0

#include "app_led.h"

#include <stdbool.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mosaico_module_interact.h"

#define LED_FIRST_INDEX 0
/* The board scales the LED channels by this value; 255 is the brightest. */
#define LED_MAX_BRIGHTNESS 255

static const char *TAG = "app_led";

/* Warm white (about 3000 K) for the first LED. */
static const mosaico_interact_rgb_t LED_WARM_WHITE = {
    .r = 255,
    .g = 214,
    .b = 170,
};
static const mosaico_interact_rgb_t LED_OFF = {0, 0, 0};

static SemaphoreHandle_t s_lock;
static mosaico_interact_handle_t s_board;

static esp_err_t lock_board(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    return xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE
        ? ESP_OK
        : ESP_ERR_TIMEOUT;
}

static void unlock_board(void)
{
    xSemaphoreGive(s_lock);
}

/* Open on demand so a board inserted after boot is still picked up. */
static esp_err_t ensure_board(void)
{
    if (s_board) {
        return ESP_OK;
    }
    mosaico_interact_config_t config = MOSAICO_INTERACT_DEFAULT_CONFIG();
    config.slot = MOSAICO_MODULE_MGR_SLOT_RIGHT;
    config.led_brightness = LED_MAX_BRIGHTNESS;
    const esp_err_t err = mosaico_interact_open(&config, &s_board);
    if (err != ESP_OK) {
        s_board = NULL;
        return err;
    }
    ESP_LOGI(TAG, "Interaction board ready in the right slot");
    return ESP_OK;
}

esp_err_t app_led_init(void)
{
    const esp_err_t lock_err = lock_board();
    if (lock_err != ESP_OK) {
        return lock_err;
    }
    const esp_err_t err = ensure_board();
    unlock_board();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Interaction board unavailable: %s",
                 esp_err_to_name(err));
    }
    return err;
}

esp_err_t app_led_set_first(bool on)
{
    const esp_err_t lock_err = lock_board();
    if (lock_err != ESP_OK) {
        return lock_err;
    }
    esp_err_t err = ensure_board();
    if (err == ESP_OK) {
        err = mosaico_interact_led_set(s_board, LED_FIRST_INDEX,
                                       on ? LED_WARM_WHITE : LED_OFF);
    }
    unlock_board();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LED update failed: %s", esp_err_to_name(err));
    }
    return err;
}
