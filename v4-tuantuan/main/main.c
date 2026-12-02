// SPDX-License-Identifier: Apache-2.0
#include "app_config.h"
#include "app_assistant.h"
#include "app_display.h"
#include "app_net.h"
#include "app_pet.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

#include <stdio.h>

static const char *TAG = "deskpet";

/* The chip records why it last reset; logging it tells brownout from watchdog
 * from panic without guessing. */
static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_UNKNOWN:   return "unknown";
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external-pin";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt-watchdog";
    case ESP_RST_TASK_WDT:  return "task-watchdog";
    case ESP_RST_WDT:       return "other-watchdog";
    case ESP_RST_DEEPSLEEP: return "deep-sleep-wake";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unhandled";
    }
}

/* The talk button runs on the GSP dispatch thread; hand the capture request to
 * the assistant worker and return immediately. */
static int64_t s_last_tap_us;

#define TALK_DEBOUNCE_US 400000

static void on_talk_tapped(void *ctx)
{
    app_assistant_handle_t assistant = ctx;
    const int64_t now = esp_timer_get_time();
    if (now - s_last_tap_us < TALK_DEBOUNCE_US) {
        return;
    }
    s_last_tap_us = now;
    app_assistant_talk(assistant);
}

/* The composition root retains owned handles, never controller internals. */
static struct {
    esp_gsp_handle_t ui;
    app_pet_handle_t controller;
    app_net_handle_t net;
    app_assistant_handle_t assistant;
} application;

/* Periodic, low-noise state line so the retained log always shows the last
 * known network state even when the driver floods the ring. */
static void heartbeat_task(void *arg)
{
    (void)arg;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        if (application.net == NULL) {
            ESP_LOGI(TAG, "heartbeat: net not started");
            continue;
        }
        char local[16] = {0};
        char host[16] = {0};
        app_net_local_ip(application.net, local, sizeof(local));
        app_net_host_ip(application.net, host, sizeof(host));
        ESP_LOGI(TAG, "heartbeat: local=%s host=%s ready=%d", local, host,
                 (int)app_net_is_ready(application.net));
    }
}

void app_main(void)
{
    /* The 11ax driver logs PHY rates at WARN level and buries app messages. */
    esp_log_level_set("wifi", ESP_LOG_ERROR);
    esp_log_level_set("wifi_phy", ESP_LOG_ERROR);
    esp_log_level_set("phy", ESP_LOG_ERROR);
    /* TE scheduling warnings during camera/PPA work flood the log ring and
     * evict the assistant's own diagnostics. */
    esp_log_level_set("present_te", ESP_LOG_ERROR);

    ESP_LOGW(TAG, "reset reason: %s", reset_reason_name(esp_reset_reason()));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    /* Claim the camera before GSP allocates its graphics memory: the DVP stream
     * needs large contiguous PSRAM buffers and loses that race otherwise. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_assistant_camera_preinit());
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Recovery must remain reachable even when the UI bundle cannot be loaded. */
    iris_ota_support_start();

    /* Provision shared credentials in Vibe Mode; consume them through app_config.
     * This example reads saved configuration. Networking owns connection policy. */
    app_config_wifi_t wifi;
    const esp_err_t wifi_err = app_config_load_wifi(&wifi);
    bool wifi_available = (wifi_err == ESP_OK);
    if (wifi_err == ESP_OK) {
        ESP_LOGI(TAG, "Shared Wi-Fi configuration available");
        /* A device networking component can consume wifi here before it is cleared. */
    } else if (wifi_err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "Wi-Fi unconfigured; set it up in Vibe Mode");
    } else {
        ESP_LOGW(TAG, "Shared Wi-Fi configuration unavailable (%s); check Vibe Mode settings",
                 esp_err_to_name(wifi_err));
    }


    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    /* Chinese replies come from the model, so the baked bundle cannot carry
     * every glyph: GSP rasterizes the rest from this outline font. */
    config.ttf = app_pet_dynamic_font(&config.ttf_size);
    /* A full-screen photo needs 480x480x2 = 460800 bytes of decoded cache on
     * top of the authored placeholder, which the 887 KB default cannot hold. */
    config.image_cache_bytes = 2 * 1024 * 1024;
    ESP_LOGI(TAG, "Dynamic font: %u bytes", (unsigned)config.ttf_size);
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &application.ui));
    /* The present component re-enables its own warnings during init. */
    esp_log_level_set("present_te", ESP_LOG_ERROR);
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));
    ESP_ERROR_CHECK(app_pet_create(application.ui, &application.controller));

    /* GSP retains the callback context. Device UI/controller live until reboot;
     * teardown requires quiescing GSP before app_pet_destroy(), then closing UI. */
    ESP_LOGI(TAG, "GSP desk pet ready");

    /* Networking runs after the UI so the pet is visible while mDNS resolves. */
    const app_net_config_t net_config = {
        .ssid = wifi_available ? wifi.ssid : "",
        .password = wifi_available ? wifi.password : "",
        .host = CONFIG_DESKPET_HOST_NAME,
        .port = (uint16_t)CONFIG_DESKPET_HOST_PORT,
        .connect_timeout_ms = 20000,
    };
    if (app_net_start(&net_config, &application.net) == ESP_OK) {
        char local[16] = {0};
        char host[16] = {0};
        app_net_local_ip(application.net, local, sizeof(local));
        app_net_host_ip(application.net, host, sizeof(host));
        ESP_LOGI(TAG, "net local=%s host=%s ready=%d", local, host,
                 (int)app_net_is_ready(application.net));
        if (app_net_is_ready(application.net)) {
            char body[256];
            int status = 0;
            if (app_net_get(application.net, "/v1/ping", body, sizeof(body),
                            &status) == ESP_OK) {
                ESP_LOGI(TAG, "host ping %d: %s", status, body);
            }
        } else {
            /* Keep the pet usable offline: voice will report the failure, but
             * hardware actions and the UI must not depend on the network. */
            app_pet_set_status(application.controller, "没能连上电脑");
        }

        const app_assistant_config_t assistant_config = {
            .ui = application.ui,
            .pet = application.controller,
            .net = application.net,
            .record_ms = 4000,
            .photo_size = 480,
        };
        if (app_assistant_start(&assistant_config, &application.assistant) == ESP_OK) {
            ESP_ERROR_CHECK(app_pet_set_talk_handler(application.controller,
                                                     on_talk_tapped,
                                                     application.assistant));
            ESP_LOGI(TAG, "voice assistant ready");
#ifdef CONFIG_DESKPET_SELFTEST
            app_assistant_selftest(application.assistant);
#endif
        }
    }
    mbedtls_platform_zeroize(&wifi, sizeof(wifi));
    xTaskCreate(heartbeat_task, "heartbeat", 3072, NULL, 2, NULL);
}
