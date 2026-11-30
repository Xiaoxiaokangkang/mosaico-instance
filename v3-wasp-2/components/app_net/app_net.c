// SPDX-License-Identifier: Apache-2.0
#include "app_net.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"

#define WIFI_GOT_IP_BIT BIT0
#define WIFI_WAIT_MS 15000
#define WIFI_RETRY_DELAY_US (1000 * 1000)
#define HTTP_TIMEOUT_MS 30000
#define HTTP_OPEN_RETRY_COUNT 3
#define HTTP_OPEN_RETRY_DELAY_MS 500
#define RESPONSE_MAX_BYTES 16384
#define REPLY_MAX_BYTES 512
#define CHAT_TASK_STACK_BYTES 8192
#define CHAT_TASK_PRIORITY 5

static const char *TAG = "app_net";

static EventGroupHandle_t s_wifi_events;
static esp_timer_handle_t s_retry_timer;
static atomic_bool s_started;
static atomic_bool s_busy;
static bool s_sntp_started;

/* A plausible epoch-second floor: anything older means NTP has not answered. */
#define CLOCK_SYNCED_THRESHOLD 1700000000L
#define SNTP_WAIT_TIMEOUT_MS 10000

typedef struct {
    char *system_prompt;
    char *user_prompt;
    app_config_llm_t llm;
    app_net_reply_cb_t cb;
    void *ctx;
} chat_request_t;

static void retry_connect(void *arg)
{
    (void)arg;
    esp_wifi_connect();
}

/* One SNTP client serves the pet's local clock (the "几点了" command).
 * Init runs from the Wi-Fi got-IP event; the actual sync-wait spawns a short
 * task so we do not block the system event loop for 10 seconds. */
static void sntp_wait_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "NTP client started; waiting up to %u ms for first sync...",
             SNTP_WAIT_TIMEOUT_MS);
    const esp_err_t err = esp_netif_sntp_sync_wait(
        pdMS_TO_TICKS(SNTP_WAIT_TIMEOUT_MS));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NTP sync timed out (%s); check internet access",
                 esp_err_to_name(err));
    } else {
        const time_t now = time(NULL);
        ESP_LOGI(TAG, "NTP synced; epoch=%ld", (long)now);
    }
    vTaskDelete(NULL);
}

static void start_time_sync(void)
{
    if (s_sntp_started) {
        return;
    }
    setenv("TZ", "CST-8", 1);
    tzset();
    /* Two geographically-close servers so a single blocked route does not
     * stall the whole sync. pool.ntp.org is the canonical host;
     * ntp.aliyun.com answers reliably inside mainland China.
     * wait_for_sync=true lets sntp_sync_wait() use the internal semaphore. */
    const esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        2, ESP_SNTP_SERVER_LIST("pool.ntp.org", "ntp.aliyun.com"));
    const esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NTP init failed (%s); local clock stays unset",
                 esp_err_to_name(err));
        return;
    }
    s_sntp_started = true;
    if (xTaskCreate(sntp_wait_task, "sntp_wait", 4096, NULL, 4, NULL) !=
        pdPASS) {
        ESP_LOGW(TAG, "NTP wait task could not be created");
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id,
                               void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_GOT_IP_BIT);
        ESP_LOGW(TAG, "Wi-Fi disconnected; retrying");
        if (s_retry_timer) {
            esp_timer_stop(s_retry_timer);
            esp_timer_start_once(s_retry_timer, WIFI_RETRY_DELAY_US);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, WIFI_GOT_IP_BIT);
        ESP_LOGI(TAG, "Wi-Fi connected");
        start_time_sync();
    }
}

static esp_err_t wifi_start(const app_config_wifi_t *wifi)
{
    s_wifi_events = xEventGroupCreate();
    if (!s_wifi_events) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t timer_args = {
        .callback = retry_connect,
        .name = "wifi_retry",
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_retry_timer);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    if (!esp_netif_create_default_wifi_sta()) {
        return ESP_FAIL;
    }

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) {
        return err;
    }

    wifi_config_t station = {0};
    memcpy(station.sta.ssid, wifi->ssid, sizeof(station.sta.ssid));
    memcpy(station.sta.password, wifi->password, sizeof(station.sta.password));
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &station);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    /* Keep the PHY powered: modem sleep re-enables it later, and that path
     * allocates an internal timer which fails once ESP-SR owns the heap. */
    if (err == ESP_OK) {
        err = esp_wifi_set_ps(WIFI_PS_NONE);
    }
    mbedtls_platform_zeroize(&station, sizeof(station));
    return err;
}

app_net_err_t app_net_start(void)
{
    if (atomic_load(&s_started)) {
        return APP_NET_OK;
    }
    app_config_wifi_t wifi;
    esp_err_t err = app_config_load_wifi(&wifi);
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(&wifi, sizeof(wifi));
        ESP_LOGW(TAG, "Wi-Fi unconfigured (%s)", esp_err_to_name(err));
        return APP_NET_ERR_NOT_CONFIGURED;
    }
    err = wifi_start(&wifi);
    mbedtls_platform_zeroize(&wifi, sizeof(wifi));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi start failed (%s)", esp_err_to_name(err));
        return APP_NET_ERR_WIFI;
    }
    atomic_store(&s_started, true);
    ESP_LOGI(TAG, "Wi-Fi station started");
    return APP_NET_OK;
}

static void copy_bounded_utf8(char *destination, size_t capacity,
                              const char *source)
{
    while (*source == ' ' || *source == '\t' || *source == '\r' ||
           *source == '\n') {
        ++source;
    }
    size_t length = strlen(source);
    while (length > 0 && (source[length - 1] == ' ' || source[length - 1] == '\t' ||
                          source[length - 1] == '\r' ||
                          source[length - 1] == '\n')) {
        --length;
    }
    if (length >= capacity) {
        length = capacity - 1;
        /* Never cut a UTF-8 sequence in the middle. */
        while (length > 0 &&
               ((unsigned char)source[length] & 0xC0) == 0x80) {
            --length;
        }
    }
    memcpy(destination, source, length);
    destination[length] = '\0';
}

static void trim_whitespace_in_place(char *text)
{
    size_t start = 0;
    while (text[start] == ' ' || text[start] == '\t' || text[start] == '\r' ||
           text[start] == '\n') {
        ++start;
    }
    if (start > 0) {
        memmove(text, text + start, strlen(text + start) + 1);
    }
    size_t end = strlen(text);
    while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                       text[end - 1] == '\r' || text[end - 1] == '\n')) {
        text[--end] = '\0';
    }
}

/* Some gateways answer with SSE chunks ("data: {...}") even for a
 * non-streaming request; concatenate the delta contents as a fallback. */
static app_net_err_t parse_stream(const char *body, char *out, size_t out_size)
{
    size_t used = 0;
    out[0] = '\0';
    const char *line = body;
    while (line && *line) {
        const char *end = strchr(line, '\n');
        const size_t length = end ? (size_t)(end - line) : strlen(line);
        if (length > 5 && strncmp(line, "data:", 5) == 0) {
            const char *json = line + 5;
            size_t json_length = length - 5;
            while (json_length > 0 && (*json == ' ' || *json == '\t')) {
                ++json;
                --json_length;
            }
            while (json_length > 0 && json[json_length - 1] == '\r') {
                --json_length;
            }
            if (json_length < 6 || strncmp(json, "[DONE]", 6) != 0) {
                cJSON *chunk = cJSON_ParseWithLength(json, json_length);
                if (chunk) {
                    const cJSON *choices =
                        cJSON_GetObjectItemCaseSensitive(chunk, "choices");
                    const cJSON *first = cJSON_IsArray(choices)
                        ? cJSON_GetArrayItem(choices, 0)
                        : NULL;
                    const cJSON *delta =
                        cJSON_GetObjectItemCaseSensitive(first, "delta");
                    const cJSON *content =
                        cJSON_GetObjectItemCaseSensitive(delta, "content");
                    if (cJSON_IsString(content) && content->valuestring) {
                        const size_t fragment = strlen(content->valuestring);
                        if (used + fragment < out_size) {
                            memcpy(out + used, content->valuestring, fragment);
                            used += fragment;
                            out[used] = '\0';
                        }
                    }
                    cJSON_Delete(chunk);
                }
            }
        }
        if (!end) {
            break;
        }
        line = end + 1;
    }
    if (used == 0) {
        return APP_NET_ERR_PARSE;
    }
    trim_whitespace_in_place(out);
    return out[0] ? APP_NET_OK : APP_NET_ERR_PARSE;
}

static app_net_err_t parse_reply(const char *json, char *out, size_t out_size)
{
    cJSON *document = cJSON_Parse(json);
    app_net_err_t result = APP_NET_ERR_PARSE;
    if (document) {
        const cJSON *choices =
            cJSON_GetObjectItemCaseSensitive(document, "choices");
        const cJSON *first = cJSON_IsArray(choices)
            ? cJSON_GetArrayItem(choices, 0)
            : NULL;
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(first, "message");
        const cJSON *content =
            cJSON_GetObjectItemCaseSensitive(message, "content");
        if (cJSON_IsString(content) && content->valuestring &&
            content->valuestring[0]) {
            copy_bounded_utf8(out, out_size, content->valuestring);
            result = out[0] ? APP_NET_OK : APP_NET_ERR_PARSE;
        }
        cJSON_Delete(document);
    }
    if (result == APP_NET_OK) {
        return result;
    }
    /* Plain JSON failed or lacked content: try the SSE chunk form. */
    return parse_stream(json, out, out_size);
}

static app_net_err_t request_chat(const chat_request_t *request, char *out,
                                  size_t out_size)
{
    char url[256];
    const int url_length = snprintf(url, sizeof(url), "%s/chat/completions",
                                    request->llm.api_base);
    if (url_length < 0 || (size_t)url_length >= sizeof(url)) {
        return APP_NET_ERR_HTTP;
    }

    cJSON *body = cJSON_CreateObject();
    if (!body) {
        return APP_NET_ERR_HTTP;
    }
    cJSON *messages = cJSON_AddArrayToObject(body, "messages");
    cJSON *system = cJSON_CreateObject();
    cJSON *user = cJSON_CreateObject();
    if (!messages || !system || !user ||
        !cJSON_AddStringToObject(body, "model", request->llm.model) ||
        !cJSON_AddNumberToObject(body, "max_tokens", 160) ||
        !cJSON_AddBoolToObject(body, "stream", cJSON_False)) {
        cJSON_Delete(body);
        cJSON_Delete(system);
        cJSON_Delete(user);
        return APP_NET_ERR_HTTP;
    }
    cJSON_AddStringToObject(system, "role", "system");
    cJSON_AddStringToObject(system, "content",
                            request->system_prompt ? request->system_prompt : "");
    cJSON_AddStringToObject(user, "role", "user");
    cJSON_AddStringToObject(user, "content", request->user_prompt);
    cJSON_AddItemToArray(messages, system);
    cJSON_AddItemToArray(messages, user);
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!payload) {
        return APP_NET_ERR_HTTP;
    }

    const esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(payload);
        return APP_NET_ERR_HTTP;
    }

    char authorization[300];
    snprintf(authorization, sizeof(authorization), "Bearer %s",
             request->llm.api_key);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", authorization);

    app_net_err_t result = APP_NET_ERR_HTTP;
    char *response = heap_caps_calloc(1, RESPONSE_MAX_BYTES,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t payload_size = strlen(payload);
    esp_err_t err = ESP_FAIL;
    for (int attempt = 1; attempt <= HTTP_OPEN_RETRY_COUNT; ++attempt) {
        err = esp_http_client_open(client, payload_size);
        if (err == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "Chat transport open failed (%s) attempt %d/%d",
                 esp_err_to_name(err), attempt, HTTP_OPEN_RETRY_COUNT);
        if (attempt < HTTP_OPEN_RETRY_COUNT) {
            vTaskDelay(pdMS_TO_TICKS(HTTP_OPEN_RETRY_DELAY_MS));
        }
    }
    if (err == ESP_OK) {
        esp_http_client_write(client, payload, payload_size);
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        /* Harvest the server Date header to set the local clock. SNTP UDP is
         * commonly blocked on home Wi-Fi, but HTTPS 443 is already working for
         * the chat round-trip, so piggyback on that. */
        char *date_str = NULL;
        if (esp_http_client_get_response_header(client, "Date",
                                                &date_str) == ESP_OK &&
            date_str) {
            struct tm t = {0};
            if (strptime(date_str, "%a, %d %b %Y %H:%M:%S GMT", &t) != NULL) {
                /* mktime treats its input as local time; we feed it a UTC tm
                 * with TZ temporarily cleared so the conversion is identity. */
                const char *old_tz = getenv("TZ");
                setenv("TZ", "GMT", 1);
                tzset();
                const time_t epoch = mktime(&t);
                if (epoch != (time_t)-1 && epoch > CLOCK_SYNCED_THRESHOLD) {
                    const struct timeval tv = {.tv_sec = epoch};
                    if (settimeofday(&tv, NULL) == 0) {
                        ESP_LOGI(TAG,
                                 "Local clock set from HTTP Date: %s "
                                 "(epoch=%ld)",
                                 date_str, (long)epoch);
                    }
                }
                if (old_tz) {
                    setenv("TZ", old_tz, 1);
                } else {
                    unsetenv("TZ");
                }
                tzset();
            }
        }
        const int64_t declared = esp_http_client_get_content_length(client);
        int total = 0;
        while (response && total < RESPONSE_MAX_BYTES - 1) {
            const int read = esp_http_client_read(
                client, response + total, RESPONSE_MAX_BYTES - 1 - total);
            if (read < 0) {
                ESP_LOGW(TAG, "Chat body read failed");
                break;
            }
            if (read == 0) {
                break;
            }
            total += read;
        }
        if (status != 200) {
            ESP_LOGW(TAG, "Chat request failed with HTTP %d", status);
        } else if (response) {
            /* Preview only: never log headers, tokens or the whole body. */
            ESP_LOGI(TAG, "Chat reply: %d bytes (declared %lld)", total,
                     (long long)declared);
            if (total > 0) {
                ESP_LOGI(TAG, "Chat reply starts: %.64s", response);
            }
            result = parse_reply(response, out, out_size);
        }
        esp_http_client_close(client);
    } else {
        ESP_LOGW(TAG, "Chat transport failed (%s)", esp_err_to_name(err));
    }

    mbedtls_platform_zeroize(authorization, sizeof(authorization));
    free(response);
    esp_http_client_cleanup(client);
    free(payload);
    return result;
}

static void chat_task(void *arg)
{
    chat_request_t *request = arg;
    char reply[REPLY_MAX_BYTES] = {0};
    app_net_err_t result = APP_NET_ERR_HTTP;

    const EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, WIFI_GOT_IP_BIT, pdFALSE, pdTRUE,
        pdMS_TO_TICKS(WIFI_WAIT_MS));
    if ((bits & WIFI_GOT_IP_BIT) == 0) {
        result = APP_NET_ERR_WIFI;
    } else {
        result = request_chat(request, reply, sizeof(reply));
    }

    atomic_store(&s_busy, false);
    request->cb(result, result == APP_NET_OK ? reply : NULL, request->ctx);
    mbedtls_platform_zeroize(&request->llm, sizeof(request->llm));
    free(request->system_prompt);
    free(request->user_prompt);
    free(request);
    vTaskDelete(NULL);
}

app_net_err_t app_net_chat(const char *system_prompt, const char *user_prompt,
                           app_net_reply_cb_t cb, void *ctx)
{
    if (!user_prompt || !cb) {
        return APP_NET_ERR_INVALID_ARG;
    }
    if (!atomic_load(&s_started)) {
        return APP_NET_ERR_WIFI;
    }
    if (atomic_exchange(&s_busy, true)) {
        return APP_NET_ERR_BUSY;
    }

    chat_request_t *request = calloc(1, sizeof(*request));
    if (!request) {
        atomic_store(&s_busy, false);
        return APP_NET_ERR_NO_MEM;
    }
    request->cb = cb;
    request->ctx = ctx;
    request->system_prompt = system_prompt ? strdup(system_prompt) : NULL;
    request->user_prompt = strdup(user_prompt);
    const esp_err_t config_err = app_config_load_llm(&request->llm);
    if (config_err != ESP_OK) {
        free(request->system_prompt);
        free(request->user_prompt);
        mbedtls_platform_zeroize(&request->llm, sizeof(request->llm));
        free(request);
        atomic_store(&s_busy, false);
        return APP_NET_ERR_NOT_CONFIGURED;
    }
    if (!request->user_prompt || (system_prompt && !request->system_prompt)) {
        free(request->system_prompt);
        free(request->user_prompt);
        mbedtls_platform_zeroize(&request->llm, sizeof(request->llm));
        free(request);
        atomic_store(&s_busy, false);
        return APP_NET_ERR_NO_MEM;
    }
    if (xTaskCreate(chat_task, "pet_llm", CHAT_TASK_STACK_BYTES, request,
                    CHAT_TASK_PRIORITY, NULL) != pdPASS) {
        free(request->system_prompt);
        free(request->user_prompt);
        mbedtls_platform_zeroize(&request->llm, sizeof(request->llm));
        free(request);
        atomic_store(&s_busy, false);
        return APP_NET_ERR_NO_MEM;
    }
    return APP_NET_OK;
}

bool app_net_time_str(char *buf, size_t size)
{
    if (!buf || size < 6) {
        return false;
    }
    const time_t now = time(NULL);
    if (now < CLOCK_SYNCED_THRESHOLD) {
        return false;
    }
    struct tm local = {0};
    if (!localtime_r(&now, &local)) {
        return false;
    }
    return strftime(buf, size, "%H:%M", &local) > 0;
}
