// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Offline voice events: one wake word plus the multiple fixed commands. */
typedef enum {
    APP_VOICE_EVT_WAKE = 0,   /**< Wake word detected; ask for a command. */
    APP_VOICE_EVT_JOKE,       /**< 讲个笑话 */
    APP_VOICE_EVT_PHOTO,      /**< 拍张照片 */
    APP_VOICE_EVT_LIGHT_ON,   /**< 打开灯 */
    APP_VOICE_EVT_LIGHT_OFF,  /**< 关闭灯 */
    APP_VOICE_EVT_CHAT,       /**< 聊聊天 */
    APP_VOICE_EVT_WEATHER,    /**< 今天天气怎么样 */
    APP_VOICE_EVT_TIME,       /**< 现在几点了 */
    APP_VOICE_EVT_STORY,      /**< 讲个故事 */
    APP_VOICE_EVT_PRAISE,     /**< 夸夸我 */
    APP_VOICE_EVT_WHOAMI,     /**< 你是谁 */
    APP_VOICE_EVT_TIRED,      /**< 我有点累 */
    APP_VOICE_EVT_GOODNIGHT,  /**< 晚安 */
    APP_VOICE_EVT_THANKS,     /**< 谢谢你 */
    APP_VOICE_EVT_TIMEOUT,    /**< No command within the listening window. */
} app_voice_event_t;

/** Runs on the ESP-SR detection task; must not block.
 * heard_utf8 is the recognized Chinese command and is NULL for the wake event. */
typedef void (*app_voice_cb_t)(app_voice_event_t evt, const char *heard_utf8,
                               void *ctx);

/** Load the model partition and start microphone playback.
 * Idempotent and non-blocking once the AFE is running. Returns
 * ESP_ERR_NOT_FOUND when the "model" partition or the WakeNet model is
 * missing, ESP_ERR_NO_MEM when the AFE cannot be allocated, and ESP_OK once
 * the feed/detect tasks are created. Failures never abort the application. */
esp_err_t app_voice_start(app_voice_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
