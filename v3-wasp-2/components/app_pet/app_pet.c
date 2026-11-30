// SPDX-License-Identifier: Apache-2.0

#include "app_pet.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "app_net.h"
/* Expose the generated raw bind ids used by esp_gsp_set_image_ex(). */
#define GSP_BUNDLE_ENABLE_RAW_IDS
#include "bundle_gsp.h"

#ifdef ESP_PLATFORM
#include <stdint.h>

#include "app_camera.h"
#include "app_led.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app_pet";

/* Embedded by gsp_add_bundle(DYNAMIC_FONT ...) in the application image. */
extern const uint8_t bundle_dynamic_font_start[];
extern const uint8_t bundle_dynamic_font_end[];
#endif

static const char *const PET_SYSTEM_PROMPT =
    "你是一只圆滚滚的黄色桌宠，用简短、可爱、口语化的中文回答，"
    "每次不超过40个汉字。";

static const char *const REPLY_THINKING = "让我想想…";
static const char *const REPLY_IDLE = "你好呀，今天想聊点什么？";

/* The dot below the mouth blinks while the pet listens or answers. */
#define DOT_BLINK_US 280000

/* Only this implementation observes or mutates the pet UI state. */
struct app_pet {
    esp_gsp_handle_t ui;
    uint32_t taps;
    esp_gsp_err_t last_error;
    atomic_bool pending;
    atomic_bool photo_pending;
#ifdef ESP_PLATFORM
    esp_timer_handle_t dot_timer;
    atomic_bool listening;
    bool dot_on;
#endif
};

static void remember_error(struct app_pet *state, esp_gsp_err_t err)
{
    if (err != ESP_GSP_OK) {
        state->last_error = err;
#ifdef ESP_PLATFORM
        ESP_LOGW(TAG, "UI update failed: %d", (int)err);
#endif
    }
}

static void show_reply(struct app_pet *state, const char *text)
{
    remember_error(state, gsp_pet_reply_set_text(state->ui, text));
}

static void apply_dot_visible(struct app_pet *state, bool visible)
{
    state->dot_on = visible;
    remember_error(state, gsp_pet_dot_set_visible(state->ui, visible));
}

#ifdef ESP_PLATFORM
/* Hard on/off blink: the only dynamic effect this runtime accepts on a layer. */
static void dot_tick(void *arg)
{
    struct app_pet *state = arg;
    apply_dot_visible(state, !state->dot_on);
}
#endif

/* Enter the listening look: dot visible and blinking. */
static void start_listening(struct app_pet *state)
{
    apply_dot_visible(state, true);
#ifdef ESP_PLATFORM
    if (!state->dot_timer || atomic_exchange(&state->listening, true)) {
        return;
    }
    esp_timer_start_periodic(state->dot_timer, DOT_BLINK_US);
#endif
}

/* Leave the listening look: steady dot, or hide it once the dialog ends. */
static void stop_listening(struct app_pet *state)
{
#ifdef ESP_PLATFORM
    if (atomic_exchange(&state->listening, false) && state->dot_timer) {
        esp_timer_stop(state->dot_timer);
    }
#endif
    apply_dot_visible(state, false);
}

static const char *error_text(app_net_err_t err)
{
    switch (err) {
    case APP_NET_ERR_NOT_CONFIGURED:
        return "还没配置聊天的钥匙，去 Vibe Mode 里设置一下吧。";
    case APP_NET_ERR_WIFI:
        return "网络还没连上，先去 Vibe Mode 配好 Wi-Fi 呀。";
    case APP_NET_ERR_PARSE:
        return "我没听懂服务端的回答，再问我一次吧。";
    case APP_NET_ERR_HTTP:
        return "我刚刚走神了，等会儿再试一次吧。";
    default:
        return "出了点小问题，稍后再试。";
    }
}

/* Runs on the networking task; esp_gsp_set_text is safe from any task. */
static void on_llm_reply(app_net_err_t err, const char *reply, void *ctx)
{
    struct app_pet *state = ctx;
    if (!state) {
        return;
    }
    const char *text = err == APP_NET_OK && reply && reply[0]
        ? reply
        : error_text(err);
    stop_listening(state);
    show_reply(state, text);
    atomic_store(&state->pending, false);
}

static void start_chat_status(struct app_pet *state, const char *prompt,
                              const char *status)
{
    if (atomic_exchange(&state->pending, true)) {
        return;
    }
    start_listening(state);
    show_reply(state, status ? status : REPLY_THINKING);
    const app_net_err_t err = app_net_chat(PET_SYSTEM_PROMPT, prompt,
                                           on_llm_reply, state);
    if (err == APP_NET_OK) {
        return;
    }
    atomic_store(&state->pending, false);
    stop_listening(state);
    if (err == APP_NET_ERR_NOT_CONFIGURED) {
        show_reply(state, error_text(APP_NET_ERR_NOT_CONFIGURED));
    } else if (err == APP_NET_ERR_BUSY) {
        show_reply(state, "我还在想上一个问题呢。");
    } else if (err == APP_NET_ERR_WIFI) {
        show_reply(state, error_text(APP_NET_ERR_WIFI));
    } else {
        show_reply(state, "我还没准备好，等一下再问我吧。");
    }
}

static void hide_photo(struct app_pet *state)
{
    remember_error(state, gsp_pet_photo_view_set_visible(state->ui, false));
    stop_listening(state);
    show_reply(state, "还想拍就跟我说「拍张照片」。");
}

#ifdef ESP_PLATFORM
/* Runs on the GSP render/decode task once the photo has been decoded. */
static void on_photo_ready(esp_gsp_handle_t ui, uint16_t bind, gsp_err_t status,
                           void *ctx)
{
    struct app_pet *state = ctx;
    if (!state || bind != GSP_PET_BIND_PHOTO_IMAGE) {
        return;
    }
    if (status != ESP_GSP_OK) {
        ESP_LOGW(TAG, "Photo decode failed: %d", status);
        stop_listening(state);
        show_reply(state, "照片没洗出来，再拍一张试试。");
        return;
    }
    remember_error(state, gsp_pet_photo_view_set_visible(ui, true));
    stop_listening(state);
    show_reply(state, "拍好啦，点一下照片就回到我。");
}

/* Runs on a worker task: capture is slow and must not block event dispatch. */
static void photo_task(void *arg)
{
    struct app_pet *state = arg;
    const uint8_t *jpeg = NULL;
    size_t size = 0;
    ESP_LOGI(TAG, "Photo capture started");
    esp_err_t err = app_camera_capture_jpeg(&jpeg, &size);
    ESP_LOGI(TAG, "Photo capture finished: %s, %u bytes",
             esp_err_to_name(err), (unsigned)size);
    stop_listening(state);
    if (err == ESP_ERR_NOT_FOUND) {
        show_reply(state, "没找到相机模块，检查一下左槽插稳了吗。");
    } else if (err == ESP_ERR_INVALID_RESPONSE) {
        show_reply(state, "相机没出画面，把左边相机模块重新插一下再试。");
    } else if (err != ESP_OK || !jpeg || size == 0) {
        ESP_LOGW(TAG, "Camera capture failed (%s)", esp_err_to_name(err));
        show_reply(state, "相机没准备好，等会儿再试一次吧。");
    } else {
        const esp_gsp_image_options_t options = {
            .ownership = ESP_GSP_IMAGE_COPY,
            .on_complete = on_photo_ready,
            .complete_ctx = state,
        };
        esp_gsp_err_t gsp_err = esp_gsp_set_image_ex(
            state->ui, GSP_PET_BIND_PHOTO_IMAGE, jpeg, size, &options);
        remember_error(state, gsp_err);
        if (gsp_err == ESP_GSP_OK) {
            show_reply(state, "照片正在洗，稍等一下…");
        } else {
            ESP_LOGW(TAG, "Photo submission failed: %d", gsp_err);
            show_reply(state, "照片显示不出来，再试一次吧。");
        }
    }
    atomic_store(&state->photo_pending, false);
    vTaskDelete(NULL);
}
#endif

static void start_photo_status(struct app_pet *state, const char *status)
{
    if (atomic_exchange(&state->photo_pending, true)) {
        return;
    }
    start_listening(state);
    show_reply(state, status ? status : "好，看一下镜头…");
#ifdef ESP_PLATFORM
    if (xTaskCreate(photo_task, "pet_photo", 8192, state, 5, NULL) == pdPASS) {
        return;
    }
    ESP_LOGE(TAG, "Photo task alloc failed; internal %u dma %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    atomic_store(&state->photo_pending, false);
#endif
    stop_listening(state);
    show_reply(state, "相机暂时用不了。");
}

static void on_pet_event(esp_gsp_handle_t ui, const esp_gsp_event_t *event, void *ctx)
{
    struct app_pet *state = ctx;
    if (!state || !event) {
        return;
    }
    if (gsp_pet_event_is_tap_photo_close(event)) {
        hide_photo(state);
    }
}

/* The host backend has no interaction board, so the light stays a device-only
 * capability while the simulator keeps the same reply flow. */
static esp_err_t set_pet_light(bool on)
{
#ifdef ESP_PLATFORM
    return app_led_set_first(on);
#else
    (void)on;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static bool light_error_means_missing(esp_err_t err)
{
    return err == ESP_ERR_NOT_FOUND || err == ESP_ERR_TIMEOUT ||
           err == ESP_ERR_NOT_SUPPORTED;
}

static const char *voice_prompt(app_voice_event_t event)
{
    switch (event) {
    case APP_VOICE_EVT_JOKE:
        return "讲个简短的笑话。";
    case APP_VOICE_EVT_CHAT:
        return "随便聊一句，问问我今天过得怎么样。";
    case APP_VOICE_EVT_WEATHER:
        return "用一句话说说今天的天气，简短一点。";
    case APP_VOICE_EVT_STORY:
        return "讲一个三十字以内的小故事。";
    case APP_VOICE_EVT_PRAISE:
        return "用一句话夸夸我。";
    case APP_VOICE_EVT_WHOAMI:
        return "用一句话介绍你自己。";
    case APP_VOICE_EVT_TIRED:
        return "安慰我一句。";
    case APP_VOICE_EVT_GOODNIGHT:
        return "跟我说晚安，再叮嘱一句。";
    case APP_VOICE_EVT_THANKS:
        return "回应我的感谢，可爱一点。";
    default:
        return NULL;
    }
}

void app_pet_notify_wakeup(app_pet_handle_t handle)
{
    if (!handle) {
        return;
    }
    start_listening(handle);
    show_reply(handle, "我在听，请说命令…");
}

esp_gsp_err_t app_pet_handle_voice_command(app_pet_handle_t handle,
                                           app_voice_event_t event,
                                           const char *heard_utf8)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_pet *state = handle;
    if (event == APP_VOICE_EVT_WAKE) {
        start_listening(state);
        show_reply(state, "我在听，请说命令…");
        return ESP_GSP_OK;
    }
    if (event == APP_VOICE_EVT_TIMEOUT) {
        stop_listening(state);
        show_reply(state, REPLY_IDLE);
        return ESP_GSP_OK;
    }
    /* The light is wired straight to the interaction board: no network and no
     * LLM turn, so it answers immediately even when offline. */
    if (event == APP_VOICE_EVT_LIGHT_ON || event == APP_VOICE_EVT_LIGHT_OFF) {
        const bool on = event == APP_VOICE_EVT_LIGHT_ON;
        const esp_err_t light_err = set_pet_light(on);
        stop_listening(state);
        if (light_err == ESP_OK) {
            show_reply(state, on ? "好的，灯打开啦。" : "好的，灯关掉啦。");
        } else if (light_error_means_missing(light_err)) {
            show_reply(state, "没找到互动板，把它插到右边槽再试试吧。");
        } else {
            show_reply(state, on ? "灯没打开，再试一次吧。"
                                 : "灯没关掉，再试一次吧。");
        }
        return ESP_GSP_OK;
    }

    char status[96];
    const char *label = heard_utf8 && heard_utf8[0] ? heard_utf8 : "你";
    if (event == APP_VOICE_EVT_PHOTO) {
        snprintf(status, sizeof(status), "听到「%s」，看一下镜头…", label);
        start_photo_status(state, status);
        return ESP_GSP_OK;
    }
    if (event == APP_VOICE_EVT_TIME) {
        char clock[16];
        stop_listening(state);
        if (app_net_time_str(clock, sizeof(clock))) {
            snprintf(status, sizeof(status), "现在是 %s", clock);
            show_reply(state, status);
        } else {
            show_reply(state, "我还没对上时间，等联网后再说吧。");
        }
        return ESP_GSP_OK;
    }

    const char *prompt = voice_prompt(event);
    if (!prompt) {
        stop_listening(state);
        show_reply(state, "这个我还没学会，再说点别的吧。");
        return ESP_GSP_OK;
    }
    snprintf(status, sizeof(status), "听到「%s」，这就想…", label);
    start_chat_status(state, prompt, status);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_pet_apply_font(esp_gsp_config_t *config)
{
    if (!config) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
#ifdef ESP_PLATFORM
    /* Borrowed by GSP until esp_gsp_stop(); the blob lives in flash. */
    config->ttf = bundle_dynamic_font_start;
    config->ttf_size = (size_t)(bundle_dynamic_font_end -
                                bundle_dynamic_font_start);
#endif
    return ESP_GSP_OK;
}

esp_gsp_err_t app_pet_create(esp_gsp_handle_t ui, app_pet_handle_t *out_handle)
{
    if (!out_handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    if (!ui) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_pet *state = calloc(1, sizeof(*state));
    if (!state) {
        return ESP_GSP_ERR_NO_MEM;
    }
    state->ui = ui;
    state->last_error = ESP_GSP_OK;
    atomic_init(&state->pending, false);
    atomic_init(&state->photo_pending, false);
#ifdef ESP_PLATFORM
    atomic_init(&state->listening, false);
    const esp_timer_create_args_t timer_args = {
        .callback = dot_tick,
        .arg = state,
        .name = "pet_dot",
    };
    state->dot_timer = NULL;
    if (esp_timer_create(&timer_args, &state->dot_timer) != ESP_OK) {
        state->dot_timer = NULL;
    }
#endif

    esp_gsp_err_t err = esp_gsp_on_event(ui, on_pet_event, state);
    if (err != ESP_GSP_OK) {
        free(state);
        return err;
    }
    *out_handle = state;
    return ESP_GSP_OK;
}

esp_gsp_err_t app_pet_read(app_pet_handle_t handle, app_pet_snapshot_t *out_snapshot)
{
    if (!handle || !out_snapshot) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_snapshot = (app_pet_snapshot_t) {
        .taps = handle->taps,
        .last_error = handle->last_error,
    };
    return ESP_GSP_OK;
}

esp_gsp_err_t app_pet_destroy(app_pet_handle_t *handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_pet *state = *handle;
    if (!state) {
        return ESP_GSP_OK;
    }
    esp_gsp_err_t err = esp_gsp_on_event(state->ui, NULL, NULL);
    if (err != ESP_GSP_OK) {
        return err;
    }
#ifdef ESP_PLATFORM
    if (state->dot_timer) {
        (void)esp_timer_stop(state->dot_timer);
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_delete(state->dot_timer));
    }
#endif
    free(state);
    *handle = NULL;
    return ESP_GSP_OK;
}
