// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_NET_OK = 0,
    APP_NET_ERR_NOT_CONFIGURED, /* No saved Wi-Fi or LLM configuration. */
    APP_NET_ERR_WIFI,           /* Wi-Fi failed or no IP within the deadline. */
    APP_NET_ERR_HTTP,           /* TLS, transport or non-200 response. */
    APP_NET_ERR_PARSE,          /* Response lacks choices[0].message.content. */
    APP_NET_ERR_BUSY,           /* Another request is in flight. */
    APP_NET_ERR_INVALID_ARG,    /* Missing prompt or callback. */
    APP_NET_ERR_NO_MEM,         /* Allocation or task creation failed. */
} app_net_err_t;

/** Callback for one chat result; runs on the networking task, must not block.
 * reply_utf8 is NUL-terminated and only valid during the call. */
typedef void (*app_net_reply_cb_t)(app_net_err_t err, const char *reply_utf8,
                                   void *ctx);

/** Start Wi-Fi station mode from Vibe Mode shared credentials.
 * Idempotent and non-blocking; connection and retries run in the background.
 * Returns APP_NET_ERR_NOT_CONFIGURED when Wi-Fi is unconfigured. */
app_net_err_t app_net_start(void);

/** Queue one OpenAI-compatible chat completion; requires a successful start.
 * Only one request is in flight; returns APP_NET_ERR_BUSY when busy and
 * APP_NET_ERR_NOT_CONFIGURED when the LLM shared configuration is bad.
 * Prompts are copied. */
app_net_err_t app_net_chat(const char *system_prompt, const char *user_prompt,
                           app_net_reply_cb_t cb, void *ctx);

/** Copy the local wall clock as "HH:MM" once NTP has synchronized.
 * Returns false when networking never started or the clock is still unset;
 * *buf is left untouched in that case. */
bool app_net_time_str(char *buf, size_t size);

#ifdef __cplusplus
}
#endif
