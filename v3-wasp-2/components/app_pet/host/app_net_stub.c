// SPDX-License-Identifier: Apache-2.0
/* PC backend stand-in for app_net: no device NVS or sockets, canned replies. */
#include "app_net.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    app_net_reply_cb_t cb;
    void *ctx;
    char *reply;
} stub_reply_t;

static void *deliver(void *arg)
{
    stub_reply_t *work = arg;
    const char *delay = getenv("PET_STUB_DELAY_MS");
    const long delay_ms = delay ? strtol(delay, NULL, 10) : 400;
    usleep((useconds_t)(delay_ms > 0 ? delay_ms : 0) * 1000);
    work->cb(APP_NET_OK, work->reply, work->ctx);
    free(work->reply);
    free(work);
    return NULL;
}

app_net_err_t app_net_start(void)
{
    return APP_NET_OK;
}

app_net_err_t app_net_chat(const char *system_prompt, const char *user_prompt,
                           app_net_reply_cb_t cb, void *ctx)
{
    (void)system_prompt;
    if (!user_prompt || !cb) {
        return APP_NET_ERR_INVALID_ARG;
    }
    stub_reply_t *work = calloc(1, sizeof(*work));
    if (!work) {
        return APP_NET_ERR_NO_MEM;
    }
    work->cb = cb;
    work->ctx = ctx;
    const size_t capacity = strlen(user_prompt) + 192;
    work->reply = malloc(capacity);
    if (!work->reply) {
        free(work);
        return APP_NET_ERR_NO_MEM;
    }
    snprintf(work->reply, capacity, "（模拟）收到「%s」，真机连上模型后就能回答你啦。",
             user_prompt);
    pthread_t thread;
    if (pthread_create(&thread, NULL, deliver, work) != 0) {
        free(work->reply);
        free(work);
        return APP_NET_ERR_HTTP;
    }
    pthread_detach(thread);
    return APP_NET_OK;
}
