// SPDX-License-Identifier: Apache-2.0

#include "app_voice.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "bsp/esp_mosaico.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "model_path.h"

#define VOICE_WAKE_MODEL "hiesp"
#define VOICE_INPUT_GAIN_DB 36.0f
#define VOICE_MN_TIMEOUT_MS 6000
#define VOICE_FEED_STACK 6144
#define VOICE_DETECT_STACK 12288
#define VOICE_TASK_PRIORITY 5
#define VOICE_MIC_ATTEMPTS 3
#define VOICE_MIC_RETRY_MS 200

static const char *TAG = "app_voice";

/** Command ids match model/multinet_model/fst/commands_cn.txt (1-based).
 * The model loads that list itself, so no runtime esp_mn_commands_add() is
 * needed; the default list was trimmed to these 13 phrases to save RAM. */
typedef struct {
    int id;
    const char *label;
    app_voice_event_t event;
} voice_command_t;

static const voice_command_t VOICE_COMMANDS[] = {
    {1, "讲个笑话", APP_VOICE_EVT_JOKE},
    {2, "拍照", APP_VOICE_EVT_PHOTO},
    {3, "打开灯", APP_VOICE_EVT_LIGHT_ON},
    {4, "关闭灯", APP_VOICE_EVT_LIGHT_OFF},
    {5, "聊聊天", APP_VOICE_EVT_CHAT},
    {6, "今天天气怎么样", APP_VOICE_EVT_WEATHER},
    {7, "现在几点了", APP_VOICE_EVT_TIME},
    {8, "讲个故事", APP_VOICE_EVT_STORY},
    {9, "夸夸我", APP_VOICE_EVT_PRAISE},
    {10, "你是谁", APP_VOICE_EVT_WHOAMI},
    {11, "我有点累", APP_VOICE_EVT_TIRED},
    {12, "晚安", APP_VOICE_EVT_GOODNIGHT},
    {13, "谢谢你", APP_VOICE_EVT_THANKS},
    {14, "拍张照片", APP_VOICE_EVT_PHOTO},
    {15, "开灯", APP_VOICE_EVT_LIGHT_ON},
    {16, "把灯打开", APP_VOICE_EVT_LIGHT_ON},
    {17, "关灯", APP_VOICE_EVT_LIGHT_OFF},
    {18, "把灯关掉", APP_VOICE_EVT_LIGHT_OFF},
};

static const size_t VOICE_COMMAND_COUNT =
    sizeof(VOICE_COMMANDS) / sizeof(VOICE_COMMANDS[0]);

static const esp_afe_sr_iface_t *s_afe;
static esp_afe_sr_data_t *s_afe_data;
static esp_mn_iface_t *s_multinet;
static model_iface_data_t *s_mn_data;
static app_voice_cb_t s_callback;
static void *s_callback_ctx;
static bool s_started;
static volatile bool s_running;

static void notify(app_voice_event_t event, const char *label)
{
    if (s_callback) {
        s_callback(event, label, s_callback_ctx);
    }
}

static const voice_command_t *command_by_id(int id)
{
    for (size_t i = 0; i < VOICE_COMMAND_COUNT; ++i) {
        if (VOICE_COMMANDS[i].id == id) {
            return &VOICE_COMMANDS[i];
        }
    }
    return NULL;
}

static void feed_task(void *arg)
{
    (void)arg;

    esp_codec_dev_handle_t mic = NULL;
    for (int attempt = 1; attempt <= VOICE_MIC_ATTEMPTS && !mic; ++attempt) {
        mic = bsp_audio_codec_microphone_init();
        if (!mic) {
            ESP_LOGW(TAG, "Microphone init failed (%d/%d)", attempt,
                     VOICE_MIC_ATTEMPTS);
            vTaskDelay(pdMS_TO_TICKS(VOICE_MIC_RETRY_MS));
        }
    }
    if (!mic) {
        ESP_LOGE(TAG, "Microphone unavailable; voice input disabled");
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    esp_codec_dev_sample_info_t input = {
        .sample_rate = 16000,
        .bits_per_sample = 16,
        .channel = 1,
        .channel_mask = 0,
    };
    if (esp_codec_dev_open(mic, &input) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Microphone open failed; voice input disabled");
        s_running = false;
        vTaskDelete(NULL);
        return;
    }
    (void)esp_codec_dev_set_in_gain(mic, VOICE_INPUT_GAIN_DB);

    const int chunk = s_afe->get_feed_chunksize(s_afe_data);
    const int channels = s_afe->get_feed_channel_num(s_afe_data);
    const size_t bytes = (size_t)chunk * sizeof(int16_t) * (size_t)channels;
    /* PSRAM: internal DMA-capable RAM must stay free for the LCD and Wi-Fi. */
    int16_t *buffer = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!buffer) {
        ESP_LOGE(TAG, "Feed buffer allocation failed (%u bytes)",
                 (unsigned)bytes);
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Microphone streaming at 16 kHz");
    while (s_running) {
        if (esp_codec_dev_read(mic, buffer, (int)bytes) != ESP_CODEC_DEV_OK) {
            continue;
        }
        s_afe->feed(s_afe_data, buffer);
    }

    free(buffer);
    vTaskDelete(NULL);
}

static void detect_task(void *arg)
{
    (void)arg;

    bool waiting_for_command = false;
    while (s_running) {
        afe_fetch_result_t *result = s_afe->fetch(s_afe_data);
        if (!result || result->ret_value != ESP_OK) {
            continue;
        }
        static bool first_fetch;
        if (!first_fetch) {
            first_fetch = true;
            ESP_LOGI(TAG, "AFE pipeline running");
        }

        if (result->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, "Wake word detected");
            s_multinet->clean(s_mn_data);
            waiting_for_command = true;
            notify(APP_VOICE_EVT_WAKE, NULL);
        }

        if (!waiting_for_command) {
            continue;
        }

        const esp_mn_state_t state = s_multinet->detect(s_mn_data, result->data);
        if (state == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *results = s_multinet->get_results(s_mn_data);
            if (results && results->num > 0) {
                const int id = results->command_id[0];
                const voice_command_t *command = command_by_id(id);
                ESP_LOGI(TAG, "Command id=%d: %s", id, results->string);
                if (command) {
                    notify(command->event, command->label);
                }
            }
            waiting_for_command = false;
            s_afe->enable_wakenet(s_afe_data);
        } else if (state == ESP_MN_STATE_TIMEOUT) {
            ESP_LOGI(TAG, "Command timeout; waiting for the wake word");
            waiting_for_command = false;
            s_afe->enable_wakenet(s_afe_data);
            if (s_callback) {
                s_callback(APP_VOICE_EVT_TIMEOUT, NULL, s_callback_ctx);
            }
        }
    }

    vTaskDelete(NULL);
}

static esp_err_t multinet_start(srmodel_list_t *models)
{
    char *name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_CHINESE);
    if (!name) {
        ESP_LOGE(TAG, "MultiNet Chinese model missing from the model partition");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "MultiNet model: %s", name);
    s_multinet = esp_mn_handle_from_name(name);
    if (!s_multinet) {
        return ESP_ERR_NOT_FOUND;
    }
    s_mn_data = s_multinet->create(name, VOICE_MN_TIMEOUT_MS);
    if (!s_mn_data) {
        ESP_LOGE(TAG, "MultiNet create failed; internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "MultiNet ready; internal %u (dma %u), %u commands",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)VOICE_COMMAND_COUNT);
    return ESP_OK;
}

esp_err_t app_voice_start(app_voice_cb_t cb, void *ctx)
{
    if (s_started) {
        return ESP_OK;
    }
    s_callback = cb;
    s_callback_ctx = ctx;

    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGE(TAG, "Model partition unavailable; voice input disabled");
        return ESP_ERR_NOT_FOUND;
    }
    char *wake_name = esp_srmodel_filter(models, ESP_WN_PREFIX, VOICE_WAKE_MODEL);
    if (!wake_name) {
        ESP_LOGE(TAG, "WakeNet model %s missing from the model partition",
                 VOICE_WAKE_MODEL);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "WakeNet model: %s", wake_name);

    afe_config_t *config = afe_config_init("M", models, AFE_TYPE_SR,
                                           AFE_MODE_LOW_COST);
    if (!config) {
        return ESP_ERR_NO_MEM;
    }
    config->aec_init = false;
    config->se_init = false;
    config->ns_init = false;
    config->vad_init = true;
    config->vad_mode = VAD_MODE_3;
    config->wakenet_init = true;
    config->wakenet_model_name = wake_name;
    config->wakenet_mode = DET_MODE_90;
    config->agc_init = true;
    /* The display, Wi-Fi PHY and ESP-Iris already own most internal RAM;
     * AFE working buffers must live in PSRAM or Wi-Fi aborts on timer alloc. */
    config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    s_afe = esp_afe_handle_from_config(config);
    if (!s_afe) {
        afe_config_free(config);
        return ESP_ERR_NOT_FOUND;
    }
    s_afe_data = s_afe->create_from_config(config);
    afe_config_free(config);
    if (!s_afe_data) {
        ESP_LOGE(TAG, "AFE create failed; internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "AFE ready; internal free %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    const esp_err_t err = multinet_start(models);
    if (err != ESP_OK) {
        return err;
    }

    s_running = true;
    /* PSRAM-backed stacks: internal DRAM is the scarce resource once the
     * display, Wi-Fi and ESP-SR buffers are resident. */
    if (xTaskCreatePinnedToCoreWithCaps(detect_task, "voice_detect",
                                        VOICE_DETECT_STACK, NULL,
                                        VOICE_TASK_PRIORITY, NULL, 1,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "Detect task alloc failed; internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCoreWithCaps(feed_task, "voice_feed",
                                        VOICE_FEED_STACK, NULL,
                                        VOICE_TASK_PRIORITY, NULL, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "Feed task alloc failed; internal free %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "Listening for \"Hi ESP\" and %u commands",
             (unsigned)VOICE_COMMAND_COUNT);
    return ESP_OK;
}
