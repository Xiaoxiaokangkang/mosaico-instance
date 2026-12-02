// SPDX-License-Identifier: Apache-2.0

#include "app_assistant.h"

/* Raw scene-local ids (GSP_PET_BIND_*) are gated behind this switch. */
#define GSP_BUNDLE_ENABLE_RAW_IDS 1
#include "bundle_gsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#include "bsp/esp_mosaico.h"
#include "cJSON.h"
#include "esp_codec_dev.h"
#include "esp_cache.h"
#include "esp_jpeg_enc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mosaico_module_camera.h"
#include "mosaico_module_interact.h"

static const char *TAG = "assistant";

/* Opened from app_main before the display/network stack so the slot is claimed
 * before the module manager's probe cycle takes it. */
/* The camera driver releases resources behind our back (frame timeout, module
 * lease reclaim), so the state has to be explicit. A bare handle + "open" flag
 * drifts out of sync and we end up calling into freed memory. */
typedef enum {
    CAM_STATE_ABSENT = 0,   /* no handle */
    CAM_STATE_CREATED,      /* handle valid, video device not open */
    CAM_STATE_OPENED,       /* handle valid, device open, stream stopped */
    CAM_STATE_STREAMING,    /* handle valid and delivering frames */
} cam_state_t;

static mosaico_camera_handle_t s_camera;
static cam_state_t s_cam_state;

static void camera_release(void);

/* A call was rejected (ESP_ERR_INVALID_ARG also happens for a closed device
 * fd, not only for a freed handle). Release everything so the module lease is
 * returned; a bare pointer reset would strand the left slot until reboot. */
static void camera_abort(const char *where)
{
    ESP_LOGW(TAG, "camera call rejected in %s; releasing the handle", where);
    camera_release();
}

/* Graceful teardown. This is the ONLY place that gives the module lease back:
 * dropping the pointer without del() leaves the left slot claimed and every
 * later mosaico_camera_new() fails with "Claim camera subboard failed". */
static void camera_release(void)
{
    if (s_camera == NULL) {
        s_cam_state = CAM_STATE_ABSENT;
        return;
    }
    if (s_cam_state == CAM_STATE_STREAMING) {
        mosaico_camera_stop_stream(s_camera);
        s_cam_state = CAM_STATE_OPENED;
    }
    if (s_cam_state >= CAM_STATE_OPENED) {
        if (mosaico_camera_close(s_camera) == ESP_OK) {
            s_cam_state = CAM_STATE_CREATED;
        }
    }
    if (mosaico_camera_del(s_camera) == ESP_OK) {
        s_camera = NULL;
        s_cam_state = CAM_STATE_ABSENT;
    } else {
        /* Resources still held: keep the handle so a later attempt can retry
         * instead of leaking the lease forever. */
        ESP_LOGE(TAG, "camera delete deferred; keeping the handle");
        s_cam_state = CAM_STATE_CREATED;
    }
}

#define RECORD_SAMPLE_RATE 16000
#define RECORD_CHANNELS    1
#define RECORD_BITS        16
#define MAX_RECORD_MS      8000
#define RECORD_BYTES(ms)   ((RECORD_SAMPLE_RATE) * (RECORD_BITS) / 8 * (ms) / 1000)
#define WAV_HEADER_BYTES   44
#define UI_TICK_MS         100
#define MAX_ACTIONS        4

/* UI state is produced by the worker and applied on the GSP dispatch thread:
 * GSP setters are not safe to call from an arbitrary task. */
typedef struct {
    char reply[256];
    char status[64];
    app_pet_mood_t mood;
    bool has_mood;
    bool show_photo;
    bool dirty;
} ui_state_t;

struct app_assistant {
    esp_gsp_handle_t gsp;
    app_pet_handle_t pet;
    app_net_handle_t net;
    uint32_t record_ms;
    SemaphoreHandle_t request;
    SemaphoreHandle_t ui_lock;
    ui_state_t ui;
    void *ui_timer;
    TaskHandle_t task;
    TaskHandle_t effect_task;
    mosaico_interact_handle_t interact;
    volatile int effect;          /* 0 none, 1 fill, 2 breathe, 3 rainbow, 4 blink */
    volatile uint8_t eff_r, eff_g, eff_b;
    volatile uint8_t eff_level;   /* 0..100 */
    mosaico_camera_handle_t camera;
    uint16_t photo_side;
    uint16_t *canvas_buf;         /* RGB565 canvas, one buffer reused forever */
    volatile bool busy;
    bool running;
};

/* mood < 0 keeps the current expression. */
static void ui_publish(struct app_assistant *state, const char *status,
                       const char *reply, int mood)
{
    xSemaphoreTake(state->ui_lock, portMAX_DELAY);
    if (status != NULL) {
        snprintf(state->ui.status, sizeof(state->ui.status), "%s", status);
    }
    if (reply != NULL) {
        snprintf(state->ui.reply, sizeof(state->ui.reply), "%s", reply);
    }
    if (mood >= 0) {
        state->ui.mood = (app_pet_mood_t)mood;
        state->ui.has_mood = true;
    }
    state->ui.dirty = true;
    xSemaphoreGive(state->ui_lock);
}

/* GSP dispatch thread: translate queued state into widget updates. */
static void ui_tick(esp_gsp_handle_t ui, void *ctx)
{
    struct app_assistant *state = ctx;
    (void)ui;
    app_pet_service_photo_dismiss(state->pet);
    ui_state_t copy;
    xSemaphoreTake(state->ui_lock, portMAX_DELAY);
    if (!state->ui.dirty) {
        xSemaphoreGive(state->ui_lock);
        return;
    }
    copy = state->ui;
    state->ui.dirty = false;
    xSemaphoreGive(state->ui_lock);

    if (copy.has_mood) {
        app_pet_set_mood(state->pet, copy.mood);
    }
    app_pet_show_photo(state->pet, copy.show_photo);
    app_pet_set_status(state->pet, copy.status);
    if (copy.reply[0] != '\0') {
        app_pet_set_reply(state->pet, copy.reply);
    }
}

/* ---- audio ---- */

static esp_err_t record_clip(struct app_assistant *state, uint8_t **out_wav,
                             size_t *out_len)
{
    const size_t pcm_bytes = RECORD_BYTES(state->record_ms);
    const size_t total = pcm_bytes + WAV_HEADER_BYTES;
    uint8_t *buffer = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        ESP_LOGE(TAG, "no memory for %u-byte clip", (unsigned)total);
        return ESP_ERR_NO_MEM;
    }

    esp_codec_dev_handle_t mic = bsp_audio_codec_microphone_init();
    if (mic == NULL) {
        ESP_LOGE(TAG, "microphone unavailable");
        free(buffer);
        return ESP_FAIL;
    }
    esp_codec_dev_sample_info_t info = {
        .sample_rate = RECORD_SAMPLE_RATE,
        .bits_per_sample = RECORD_BITS,
        .channel = RECORD_CHANNELS,
    };
    if (esp_codec_dev_open(mic, &info) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "cannot open microphone at %d Hz", RECORD_SAMPLE_RATE);
        free(buffer);
        return ESP_FAIL;
    }
    esp_codec_dev_set_in_gain(mic, 30.0f);

    uint8_t *pcm = buffer + WAV_HEADER_BYTES;
    size_t got = 0;
    esp_err_t err = ESP_OK;
    while (got < pcm_bytes) {
        const size_t chunk = pcm_bytes - got > 4096 ? 4096 : pcm_bytes - got;
        if (esp_codec_dev_read(mic, pcm + got, (int)chunk) != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "microphone read failed at %u", (unsigned)got);
            err = ESP_FAIL;
            break;
        }
        got += chunk;
    }
    esp_codec_dev_close(mic);
    if (err != ESP_OK) {
        free(buffer);
        return err;
    }

    /* RIFF/WAVE header for 16-bit mono PCM. */
    const uint32_t data_len = (uint32_t)got;
    const uint32_t riff_len = data_len + 36;
    uint8_t *h = buffer;
    memcpy(h + 0, "RIFF", 4);
    memcpy(h + 4, &riff_len, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    const uint32_t fmt_len = 16;
    const uint16_t audio_format = 1, channels = RECORD_CHANNELS;
    const uint32_t rate = RECORD_SAMPLE_RATE;
    const uint32_t byte_rate = RECORD_SAMPLE_RATE * RECORD_CHANNELS * RECORD_BITS / 8;
    const uint16_t block_align = RECORD_CHANNELS * RECORD_BITS / 8;
    const uint16_t bits = RECORD_BITS;
    memcpy(h + 16, &fmt_len, 4);
    memcpy(h + 20, &audio_format, 2);
    memcpy(h + 22, &channels, 2);
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &byte_rate, 4);
    memcpy(h + 32, &block_align, 2);
    memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data_len, 4);

    *out_wav = buffer;
    *out_len = data_len + WAV_HEADER_BYTES;
    return ESP_OK;
}


/* The module must stay initialised: closing it deinitialises the LED strip and
 * the lights go dark, which looked like a one-off flash. */
static mosaico_interact_handle_t ensure_interact(struct app_assistant *state)
{
    if (state->camera != NULL) {
        camera_release();
        state->camera = NULL;
    }
    if (state->interact != NULL) {
        return state->interact;
    }
    mosaico_interact_config_t config = MOSAICO_INTERACT_DEFAULT_CONFIG();
    /* The module default is 32/255 (~12%), which made our own level scaling
     * almost invisible; drive the strip at full brightness and let the action's
     * "brightness" field control the visible level. */
    config.led_brightness = 255;
    if (mosaico_interact_open(&config, &state->interact) != ESP_OK) {
        state->interact = NULL;
        return NULL;
    }
    return state->interact;
}

static void effect_writer(void *arg)
{
    struct app_assistant *state = arg;
    unsigned tick = 0;
    while (state->running) {
        const mosaico_interact_handle_t dev = ensure_interact(state);
        if (dev != NULL) {
            mosaico_interact_rgb_t c = {0};
            const uint8_t level = state->eff_level;
            const uint8_t r = state->eff_r, g = state->eff_g, b = state->eff_b;
            switch (state->effect) {
            case 2: { /* breathe: 20%..100% of the requested level */
                const float phase = (float)(tick % 40) / 40.0f;
                const float wave = 0.2f + 0.8f * (0.5f - 0.5f * cosf(phase * 6.2831853f));
                c.r = (uint8_t)(r * level * wave / 100);
                c.g = (uint8_t)(g * level * wave / 100);
                c.b = (uint8_t)(b * level * wave / 100);
                break;
            }
            case 3: { /* rainbow: rotate hue per tick */
                const float hue = (float)(tick % 60) / 60.0f * 6.2831853f;
                c.r = (uint8_t)((0.5f + 0.5f * sinf(hue)) * 255 * level / 100);
                c.g = (uint8_t)((0.5f + 0.5f * sinf(hue + 2.094f)) * 255 * level / 100);
                c.b = (uint8_t)((0.5f + 0.5f * sinf(hue + 4.188f)) * 255 * level / 100);
                break;
            }
            case 4: { /* blink: on/off every 400 ms */
                const bool on = (tick / 8) % 2 == 0;
                c.r = on ? (uint8_t)(r * level / 100) : 0;
                c.g = on ? (uint8_t)(g * level / 100) : 0;
                c.b = on ? (uint8_t)(b * level / 100) : 0;
                break;
            }
            default:
                c.r = (uint8_t)(r * level / 100);
                c.g = (uint8_t)(g * level / 100);
                c.b = (uint8_t)(b * level / 100);
                break;
            }
            const esp_err_t led_err = mosaico_interact_led_fill(dev, c);
            if (led_err != ESP_OK && (tick % 40) == 0) {
                ESP_LOGW(TAG, "led_fill failed: %s", esp_err_to_name(led_err));
            }
        }
        ++tick;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    state->effect_task = NULL;
    vTaskDelete(NULL);
}

/* ---- actions ---- */

static void set_led(struct app_assistant *state, uint8_t r, uint8_t g, uint8_t b,
                    int level, int effect)
{
    state->eff_r = r;
    state->eff_g = g;
    state->eff_b = b;
    state->eff_level = (uint8_t)(level < 0 ? 0 : (level > 100 ? 100 : level));
    state->effect = effect;
    ESP_LOGI(TAG, "LED rgb=(%u,%u,%u) level=%u effect=%d", r, g, b,
             state->eff_level, effect);
}

static void apply_led(struct app_assistant *state, const cJSON *action)
{
    const cJSON *color = cJSON_GetObjectItem(action, "color");
    const cJSON *bright = cJSON_GetObjectItem(action, "brightness");
    const int level = cJSON_IsNumber(bright) ? bright->valueint : 60;
    if (!cJSON_IsString(color)) {
        return;
    }
    const char *hex = color->valuestring;
    if (strcmp(hex, "off") == 0) {
        set_led(state, 0, 0, 0, 0, 1);
        return;
    }
    if (hex[0] == '#' && strlen(hex) >= 7) {
        unsigned r = 0, g = 0, b = 0;
        if (sscanf(hex + 1, "%2x%2x%2x", &r, &g, &b) == 3) {
            set_led(state, (uint8_t)r, (uint8_t)g, (uint8_t)b, level, 1);
        }
    }
}

static void apply_effect(struct app_assistant *state, const cJSON *action)
{
    const cJSON *name = cJSON_GetObjectItem(action, "name");
    const cJSON *bright = cJSON_GetObjectItem(action, "brightness");
    const int level = cJSON_IsNumber(bright) ? bright->valueint : 60;
    if (!cJSON_IsString(name)) {
        return;
    }
    const char *mode = name->valuestring;
    if (strcmp(mode, "off") == 0) {
        set_led(state, 0, 0, 0, 0, 1);
    } else if (strcmp(mode, "breathe") == 0) {
        set_led(state, 0xFF, 0xB7, 0x4D, level, 2);
    } else if (strcmp(mode, "rainbow") == 0) {
        set_led(state, 0xFF, 0xFF, 0xFF, level, 3);
    } else if (strcmp(mode, "blink") == 0) {
        set_led(state, 0xFF, 0xFF, 0xFF, level, 4);
    }
}

/* UYVY 4:2:2 -> centre-cropped square RGB565. */
static void uyvy_to_rgb565(const uint8_t *src, size_t stride, int width, int height,
                           uint16_t *dst, int side)
{
    const int crop = width < height ? width : height;
    const int x0 = (width - crop) / 2;
    const int y0 = (height - crop) / 2;
    const uint32_t step = ((uint32_t)crop << 16) / (uint32_t)side;

    /* The module sits rotated in its slot, so the shot is displayed rotated 90
     * degrees counter-clockwise: output row `oy` comes from the source column
     * `side-1-oy`, and output column `ox` becomes the source row `ox`. The crop
     * is square, so the rotation needs no letterboxing or re-scaling. */
    for (int oy = 0; oy < side; ++oy) {
        const int sx = x0 + (int)((step * (uint32_t)(side - 1 - oy)) >> 16);
        const uint8_t *column = src + (size_t)(sx & ~1) * 2;
        for (int ox = 0; ox < side; ++ox) {
            const int sy = y0 + (int)((step * (uint32_t)ox) >> 16);
            const uint8_t *p = column + (size_t)sy * stride;
            const int y = (sx & 1) ? p[3] : p[1];
            const int u = (int)p[0] - 128;
            const int v = (int)p[2] - 128;
            int r = y + ((1436 * v) >> 10);
            int g = y - ((352 * u + 731 * v) >> 10);
            int b = y + ((1815 * u) >> 10);
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            dst[(size_t)oy * side + ox] =
                (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
}

/* The module keeps the V4L2 device registered across handle lifetimes, so
 * creating/destroying one per shot collides with itself. Open once, keep the
 * stream running, and dequeue a single frame per photo. */
esp_err_t app_assistant_camera_preinit(void)
{
    if (s_camera != NULL) {
        return s_cam_state >= CAM_STATE_OPENED ? ESP_OK : ESP_FAIL;
    }
    mosaico_camera_config_t config = MOSAICO_CAMERA_DEFAULT_CONFIG();
    config.frame_timeout_ms = 1200;
    config.buffer_count = 2;

    /* Create the handle exactly once: close() leaves the V4L2 device
     * registered, so re-creating on the same slot double-registers it and the
     * driver asserts. */
    for (int attempt = 1; attempt <= 20; ++attempt) {
        esp_err_t err = mosaico_camera_new(&config, &s_camera);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "camera preinit: new ok on attempt %d", attempt);
            break;
        }
        s_camera = NULL;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (s_camera == NULL) {
        ESP_LOGE(TAG, "camera preinit: slot never became available");
        return ESP_FAIL;
    }
    s_cam_state = CAM_STATE_CREATED;

    for (int attempt = 1; attempt <= 3 && s_cam_state < CAM_STATE_OPENED; ++attempt) {
        const esp_err_t err = mosaico_camera_open(s_camera);
        ESP_LOGI(TAG, "camera preinit: open attempt %d -> %s", attempt,
                 esp_err_to_name(err));
        if (err == ESP_OK) {
            s_cam_state = CAM_STATE_OPENED;
            break;
        }
        if (err == ESP_ERR_INVALID_ARG) {
            camera_abort("preinit open");
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    if (s_cam_state < CAM_STATE_OPENED) {
        return ESP_FAIL;
    }

    mosaico_camera_set_power_down(s_camera, false);
    vTaskDelay(pdMS_TO_TICKS(100));
    const esp_err_t stream = mosaico_camera_start_stream(s_camera);
    ESP_LOGI(TAG, "camera preinit: stream -> %s", esp_err_to_name(stream));
    if (stream == ESP_OK) {
        s_cam_state = CAM_STATE_STREAMING;
    }
    /* A failed stream start is not fatal: capture() retries it once. */
    return ESP_OK;
}

static esp_err_t ensure_camera(struct app_assistant *state)
{
    if (s_camera == NULL) {
        const esp_err_t err = app_assistant_camera_preinit();
        if (err != ESP_OK && s_camera == NULL) {
            return ESP_FAIL;
        }
    }
    if (s_camera == NULL) {
        return ESP_FAIL;
    }
    if (s_cam_state < CAM_STATE_OPENED) {
        const esp_err_t err = mosaico_camera_open(s_camera);
        ESP_LOGI(TAG, "camera open retry -> %s", esp_err_to_name(err));
        if (err == ESP_ERR_INVALID_ARG) {
            camera_abort("open retry");
            return err;
        }
        if (err != ESP_OK) {
            return err;
        }
        s_cam_state = CAM_STATE_OPENED;
        mosaico_camera_set_power_down(s_camera, false);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    state->camera = s_camera;
    return ESP_OK;
}

/* Bring the stream up, retrying once through a sensor power cycle. */
static esp_err_t camera_ensure_streaming(void)
{
    if (s_cam_state == CAM_STATE_STREAMING) {
        return ESP_OK;
    }
    esp_err_t err = mosaico_camera_start_stream(s_camera);
    if (err == ESP_OK) {
        s_cam_state = CAM_STATE_STREAMING;
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_ARG) {
        camera_abort("start_stream");
        return err;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        /* The driver closed the device underneath us: re-open on the next try. */
        ESP_LOGW(TAG, "device closed; will re-open");
        s_cam_state = CAM_STATE_CREATED;
        return err;
    }
    ESP_LOGW(TAG, "stream start failed (%s); power-cycling the sensor",
             esp_err_to_name(err));
    mosaico_camera_stop_stream(s_camera);
    mosaico_camera_set_power_down(s_camera, true);
    vTaskDelay(pdMS_TO_TICKS(150));
    mosaico_camera_set_power_down(s_camera, false);
    vTaskDelay(pdMS_TO_TICKS(300));
    err = mosaico_camera_start_stream(s_camera);
    if (err == ESP_ERR_INVALID_ARG) {
        camera_abort("start_stream retry");
        return err;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        s_cam_state = CAM_STATE_CREATED;
        return err;
    }
    if (err == ESP_OK) {
        s_cam_state = CAM_STATE_STREAMING;
    }
    return err;
}

/* Canvas frames are borrowed: the renderer signals when it stopped using the
 * buffer, which stays allocated and is overwritten by the next capture. */
static void photo_released(void *ctx)
{
    (void)ctx;
}

static uint16_t *photo_canvas(struct app_assistant *state, int side)
{
    if (state->canvas_buf != NULL) {
        return state->canvas_buf;
    }
    state->canvas_buf = heap_caps_aligned_calloc(
        64, 1, (size_t)side * side * sizeof(uint16_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    return state->canvas_buf;
}

static void photo_hide_and_wait(struct app_assistant *state, uint32_t ms)
{
    xSemaphoreTake(state->ui_lock, portMAX_DELAY);
    state->ui.show_photo = false;
    state->ui.dirty = true;
    xSemaphoreGive(state->ui_lock);
    vTaskDelay(pdMS_TO_TICKS(ms));
}

/* Make sure the image cache can hold one decoded frame before asking for it. */
static bool photo_cache_room(struct app_assistant *state, size_t need)
{
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "photo cache check: largest=%u need=%u", (unsigned)largest,
             (unsigned)need);
    if (largest >= need) {
        return true;
    }
    ESP_LOGW(TAG, "photo cache tight; releasing the previous photo first");
    photo_hide_and_wait(state, 250);
    const size_t after = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "photo cache after release: largest=%u", (unsigned)after);
    return after >= need;
}

static esp_err_t capture_photo(struct app_assistant *state)
{
    ui_publish(state, "拍一张…", NULL, APP_PET_MOOD_THINKING);

    const int side = state->photo_side;
    ESP_LOGI(TAG, "heap@capture: psram=%u/%u internal=%u/%u dma=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    /* One decoded 480x480 frame plus replacement headroom. */
    const size_t need = (size_t)side * side * 2 + (size_t)side * side / 2;
    if (!photo_cache_room(state, need)) {
        ESP_LOGE(TAG, "not enough contiguous PSRAM for a photo");
        return ESP_ERR_NO_MEM;
    }

    /* Allocate the canvas BEFORE borrowing a frame: a failure afterwards would
     * otherwise return without handing the frame back, permanently occupying
     * one of the driver's two DMA buffers (the "second photo times out" bug). */
    uint16_t *canvas = photo_canvas(state, side);
    if (canvas == NULL) {
        ESP_LOGE(TAG, "no memory for the %dx%d canvas", side, side);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = ensure_camera(state);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "camera unavailable: %s", esp_err_to_name(err));
        return err;
    }
    err = camera_ensure_streaming();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "camera stream unavailable: %s", esp_err_to_name(err));
        return err;
    }

    /* Borrow exactly one frame. A rejected handle ends the attempt instead of
     * being retried: the driver may already have freed it. */
    mosaico_camera_frame_t frame = {0};
    err = ESP_FAIL;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        frame = (mosaico_camera_frame_t){0};
        err = mosaico_camera_get_frame(s_camera, &frame);
        if (err == ESP_OK && frame.data != NULL && frame.width > 0 && frame.height > 0) {
            break;
        }
        if (err == ESP_ERR_INVALID_ARG) {
            camera_abort("get_frame");
            return err;
        }
        ESP_LOGW(TAG, "frame attempt %d/3: %s", attempt, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (err != ESP_OK || frame.data == NULL || frame.width == 0 || frame.height == 0) {
        return err != ESP_OK ? err : ESP_FAIL;
    }

    /* From here the frame is borrowed and must go back on every path. */
    if (frame.size < (size_t)frame.width * 2) {
        ESP_LOGE(TAG, "frame size looks wrong: %u", (unsigned)frame.size);
        mosaico_camera_return_frame(s_camera, &frame);
        return ESP_ERR_INVALID_SIZE;
    }

    /* The frame lives in PSRAM behind the data cache: without invalidation the
     * CPU reads stale cache lines (typically 0xFFFF, i.e. a white screen). */
    const esp_err_t sync = esp_cache_msync(
        (void *)frame.data, frame.size,
        ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    if (sync != ESP_OK) {
        ESP_LOGW(TAG, "frame cache invalidate failed: %s", esp_err_to_name(sync));
    }

    const size_t stride = frame.bytes_per_line ? frame.bytes_per_line
                                               : (size_t)frame.width * 2;
    ESP_LOGI(TAG, "frame %ux%u fmt=0x%08x stride=%u", (unsigned)frame.width,
             (unsigned)frame.height, (unsigned)frame.pixel_format, (unsigned)stride);
    uyvy_to_rgb565(frame.data, stride, (int)frame.width, (int)frame.height,
                   canvas, side);
    /* Single return point for the borrowed frame, right after the copy. */
    mosaico_camera_return_frame(s_camera, &frame);

    /* Sample the converted pixels so a blank frame is obvious in the log. */
    {
        uint32_t sum = 0;
        for (int i = 0; i < side * side; i += 977) {
            sum += canvas[i];
        }
        ESP_LOGI(TAG, "canvas sample sum=%u mid=0x%04x", (unsigned)sum,
                 canvas[(side / 2) * side + side / 2]);
    }

    /* Our buffer feeds the display engine: flush this core's writes first. */
    const esp_err_t flush = esp_cache_msync(
        canvas, (size_t)side * side * sizeof(uint16_t), ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    if (flush != ESP_OK) {
        ESP_LOGW(TAG, "canvas cache flush failed: %s", esp_err_to_name(flush));
    }

    const esp_gsp_err_t push = esp_gsp_canvas_push(
        state->gsp, GSP_PET_BIND_PHOTO, canvas, (size_t)side * sizeof(uint16_t),
        photo_released, NULL);
    if (push != ESP_GSP_OK) {
        ESP_LOGE(TAG, "canvas push failed (%d)", (int)push);
        return ESP_FAIL;
    }

    xSemaphoreTake(state->ui_lock, portMAX_DELAY);
    state->ui.show_photo = true;
    state->ui.dirty = true;
    xSemaphoreGive(state->ui_lock);
    ESP_LOGI(TAG, "photo shown on screen");
    return ESP_OK;
}

static void apply_off(struct app_assistant *state)
{
    set_led(state, 0, 0, 0, 0, 1);
}

static void run_actions(struct app_assistant *state, const cJSON *actions)
{
    const int count = cJSON_GetArraySize(actions);
    for (int i = 0; i < count && i < MAX_ACTIONS; ++i) {
        const cJSON *action = cJSON_GetArrayItem(actions, i);
        const cJSON *type = cJSON_GetObjectItem(action, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "action %d has no type", i);
            continue;
        }
        ESP_LOGI(TAG, "executing action '%s'", type->valuestring);
        if (strcmp(type->valuestring, "led_fill") == 0) {
            apply_led(state, action);
        } else if (strcmp(type->valuestring, "led_effect") == 0) {
            apply_effect(state, action);
        } else if (strcmp(type->valuestring, "led_off") == 0) {
            apply_off(state);
        } else if (strcmp(type->valuestring, "take_photo") == 0) {
            if (capture_photo(state) == ESP_OK) {
                ui_publish(state, "拍好啦", "咔嚓！照片放在屏幕上了～", APP_PET_MOOD_HAPPY);
            } else {
                ui_publish(state, "相机没准备好", "我左边没长眼睛，摄像头没插好吧？",
                           APP_PET_MOOD_SURPRISED);
            }
        } else {
            ESP_LOGW(TAG, "action '%s' not implemented", type->valuestring);
        }
    }
}

/* ---- conversation ---- */

static void converse(struct app_assistant *state)
{
    ESP_LOGI(TAG, "photo dismissed by tap");
    xSemaphoreTake(state->ui_lock, portMAX_DELAY);
    state->ui.show_photo = false;
    xSemaphoreGive(state->ui_lock);
    ui_publish(state, "我在听…", NULL, APP_PET_MOOD_THINKING);

    uint8_t *wav = NULL;
    size_t wav_len = 0;
    if (record_clip(state, &wav, &wav_len) != ESP_OK) {
        ui_publish(state, "麦克风没准备好", "我张不开嘴…", APP_PET_MOOD_SURPRISED);
        return;
    }

    ui_publish(state, "让我想想…", NULL, APP_PET_MOOD_THINKING);

    char body[768] = {0};
    int status = 0;
    esp_err_t err = app_net_post_raw(state->net, "/v1/listen", "audio/wav", wav,
                                     wav_len, body, sizeof(body), &status);
    free(wav);
    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "ASR failed (%s, HTTP %d)", esp_err_to_name(err), status);
        ui_publish(state, "连不上电脑", "我好像听不到你…", APP_PET_MOOD_SURPRISED);
        return;
    }

    cJSON *asr = cJSON_Parse(body);
    const cJSON *text_item = asr != NULL ? cJSON_GetObjectItem(asr, "text") : NULL;
    if (!cJSON_IsString(text_item) || text_item->valuestring[0] == '\0') {
        cJSON_Delete(asr);
        ui_publish(state, "没听清", "你再说一遍嘛～", APP_PET_MOOD_SURPRISED);
        return;
    }
    ESP_LOGI(TAG, "heard: %s", text_item->valuestring);
    ui_publish(state, "听到了，正在想", NULL, APP_PET_MOOD_THINKING);

    /* Send the transcript to the model. */
    cJSON *request = cJSON_CreateObject();
    cJSON_AddStringToObject(request, "text", text_item->valuestring);
    cJSON_AddStringToObject(request, "session", "deskpet");
    char *request_text = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);
    cJSON_Delete(asr);

    char reply_body[2048] = {0};
    err = app_net_post_json(state->net, "/v1/chat", request_text, reply_body,
                            sizeof(reply_body), &status);
    free(request_text);
    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "chat failed (%s, HTTP %d)", esp_err_to_name(err), status);
        ui_publish(state, "大脑掉线了", "让我缓一下…", APP_PET_MOOD_SURPRISED);
        return;
    }

    cJSON *chat = cJSON_Parse(reply_body);
    const cJSON *reply = chat != NULL ? cJSON_GetObjectItem(chat, "reply") : NULL;
    const cJSON *actions = chat != NULL ? cJSON_GetObjectItem(chat, "actions") : NULL;
    if (cJSON_IsString(reply)) {
        ESP_LOGI(TAG, "reply: %s", reply->valuestring);
        ui_publish(state, "说完了", reply->valuestring, APP_PET_MOOD_HAPPY);
    }
    const int action_count = cJSON_IsArray(actions) ? cJSON_GetArraySize(actions) : -1;
    ESP_LOGI(TAG, "chat parsed: reply_len=%d actions=%d",
             cJSON_IsString(reply) ? (int)strlen(reply->valuestring) : -1,
             action_count);
    if (action_count > 0) {
        run_actions(state, actions);
    }
    cJSON_Delete(chat);
}

static void assistant_task(void *arg)
{
    struct app_assistant *state = arg;
    while (state->running) {
        if (xSemaphoreTake(state->request, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (!state->running) {
            break;
        }
        state->busy = true;
        converse(state);
        state->busy = false;
    }
    state->task = NULL;
    vTaskDelete(NULL);
}

/* GSP dispatch thread: the user tapped the photo to go back home. */
static void on_photo_tapped(void *ctx)
{
    struct app_assistant *state = ctx;
    ESP_LOGI(TAG, "photo dismissed by tap");
    xSemaphoreTake(state->ui_lock, portMAX_DELAY);
    state->ui.show_photo = false;
    snprintf(state->ui.status, sizeof(state->ui.status), "点一下我，跟我说话");
    snprintf(state->ui.reply, sizeof(state->ui.reply), "你好呀，我是团团～");
    state->ui.mood = APP_PET_MOOD_IDLE;
    state->ui.has_mood = true;
    state->ui.dirty = true;
    xSemaphoreGive(state->ui_lock);
    ESP_LOGI(TAG, "photo dismissed by tap");
}

esp_err_t app_assistant_start(const app_assistant_config_t *config,
                              app_assistant_handle_t *out_handle)
{
    if (config == NULL || out_handle == NULL || config->pet == NULL ||
        config->net == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_assistant *state = calloc(1, sizeof(*state));
    if (state == NULL) {
        return ESP_ERR_NO_MEM;
    }
    state->gsp = config->ui;
    state->pet = config->pet;
    state->net = config->net;
    state->photo_side = config->photo_size ? config->photo_size : 480;
    state->record_ms = config->record_ms ? config->record_ms : 4000;
    if (state->record_ms > MAX_RECORD_MS) {
        state->record_ms = MAX_RECORD_MS;
    }
    state->request = xSemaphoreCreateBinary();
    state->ui_lock = xSemaphoreCreateMutex();
    if (state->request == NULL || state->ui_lock == NULL) {
        app_assistant_stop((app_assistant_handle_t *)&state);
        return ESP_ERR_NO_MEM;
    }
    snprintf(state->ui.status, sizeof(state->ui.status), "点一下我，跟我说话");

    state->running = true;
    if (xTaskCreateWithCaps(assistant_task, "assistant", 12288, state, 5,
                            &state->task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        state->running = false;
        app_assistant_stop((app_assistant_handle_t *)&state);
        return ESP_ERR_NO_MEM;
    }
    /* Widget setters must run on the GSP dispatch thread, so the worker only
     * publishes state and this timer applies it. */
    if (xTaskCreateWithCaps(effect_writer, "led_effect", 4096, state, 3,
                            &state->effect_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        state->running = false;
        app_assistant_stop((app_assistant_handle_t *)&state);
        return ESP_ERR_NO_MEM;
    }
    state->ui_timer = esp_gsp_timer_create(state->gsp, UI_TICK_MS, ui_tick, state);
    if (state->ui_timer == NULL) {
        state->running = false;
        app_assistant_stop((app_assistant_handle_t *)&state);
        return ESP_ERR_NO_MEM;
    }
    app_pet_set_photo_handler(state->pet, on_photo_tapped, state);
    *out_handle = state;
    return ESP_OK;
}

esp_err_t app_assistant_selftest(app_assistant_handle_t handle)
{
    if (handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Capture early: the module manager cycles the slot every 250 ms and a late
     * open can find the sensor parked in power-down. */
    vTaskDelay(pdMS_TO_TICKS(300));
    ESP_LOGI(TAG, "selftest: LED blue");
    set_led(handle, 0x00, 0x66, 0xFF, 60, 1);
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGI(TAG, "selftest: photo");
    const esp_err_t err = capture_photo(handle);
    ESP_LOGI(TAG, "selftest: photo result %s", esp_err_to_name(err));
    return err;
}

void app_assistant_talk(app_assistant_handle_t handle)
{
    if (handle == NULL || handle->busy || !handle->running) {
        return;
    }
    xSemaphoreGive(handle->request);
}

esp_err_t app_assistant_stop(app_assistant_handle_t *handle)
{
    if (handle == NULL || *handle == NULL) {
        return ESP_OK;
    }
    struct app_assistant *state = *handle;
    state->running = false;
    if (state->request != NULL) {
        xSemaphoreGive(state->request);
    }
    for (int i = 0; i < 100 && state->task != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (state->camera != NULL) {
        camera_release();
        state->camera = NULL;
    }
    if (state->interact != NULL) {
        mosaico_interact_led_clear(state->interact);
        mosaico_interact_close(state->interact);
        state->interact = NULL;
    }
    if (state->ui_timer != NULL && state->gsp != NULL) {
        esp_gsp_timer_delete(state->gsp, state->ui_timer);
        state->ui_timer = NULL;
    }
    if (state->request != NULL) {
        vSemaphoreDelete(state->request);
    }
    if (state->ui_lock != NULL) {
        vSemaphoreDelete(state->ui_lock);
    }
    free(state);
    *handle = NULL;
    return ESP_OK;
}
