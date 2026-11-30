// SPDX-License-Identifier: Apache-2.0
#include "app_display.h"
#include "app_led.h"
#include "app_net.h"
#include "app_pet.h"
#include "app_voice.h"
#include "esp_heap_caps.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "esp_system.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

static const char *TAG = "voice_pet2";

/* The composition root retains owned handles, never controller internals. */
static struct {
    esp_gsp_handle_t ui;
    app_pet_handle_t controller;
} application;

/* Runs on the ESP-SR detection task; the pet echoes what it heard. */
static void on_voice_event(app_voice_event_t event, const char *heard, void *ctx)
{
    app_pet_handle_voice_command(ctx, event, heard);
}

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    /* Logged after the Iris probe because the retained ring only captures from
     * here on: 1=power-on, 4=panic, 6=task WDT, 9=brownout. */
    ESP_LOGW(TAG, "boot: reset_reason=%d internal=%u dma=%u",
             (int)esp_reset_reason(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Recovery must remain reachable even when the UI bundle cannot be loaded. */
    iris_ota_support_start();

    /* Credentials come from Vibe Mode; networking owns connection and retry
     * policy. Missing configuration leaves the UI fully usable. */
    const app_net_err_t net_err = app_net_start();
    if (net_err == APP_NET_ERR_NOT_CONFIGURED) {
        ESP_LOGI(TAG, "Wi-Fi unconfigured; set it up in Vibe Mode");
    } else if (net_err != APP_NET_OK) {
        ESP_LOGW(TAG, "Networking unavailable (%d); chat stays offline",
                 (int)net_err);
    }

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    const esp_gsp_err_t font_err = app_pet_apply_font(&config);
    if (font_err != ESP_GSP_OK) {
        ESP_LOGW(TAG, "Dynamic font unavailable (%d); static glyphs only",
                 (int)font_err);
    }
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &application.ui));
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));
    ESP_ERROR_CHECK(app_pet_create(application.ui, &application.controller));
    /* Ambient light lives on the interaction board in the right slot; a missing
     * board only disables the light command, never the pet UI. */
    (void)app_led_init();
    /* Offline wake word and commands; the UI stays usable on failure. */
    if (app_voice_start(on_voice_event, application.controller) != ESP_OK) {
        ESP_LOGW(TAG, "Voice input unavailable; the pet UI keeps working");
    }
    /* GSP retains the callback context. Device UI/controller live until reboot;
     * teardown requires quiescing GSP before app_pet_destroy(), then closing UI. */
    ESP_LOGI(TAG, "voice_pet2 pet UI ready");
}
