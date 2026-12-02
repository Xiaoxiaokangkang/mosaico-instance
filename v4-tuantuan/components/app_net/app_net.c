// SPDX-License-Identifier: Apache-2.0

#include "app_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "mdns.h"
#include "sdkconfig.h"

static const char *TAG = "app_net";

#define NET_GOT_IP_BIT   BIT0
#define NET_CONNECTED_BIT BIT1

struct app_net {
    esp_netif_t *netif;
    EventGroupHandle_t events;
    bool wifi_started;
    bool ready;
    bool static_ip;
    char host_name[96];
    uint16_t port;
    esp_ip4_addr_t host_addr;
    esp_ip4_addr_t local_addr;
};

static void on_network_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    struct app_net *net = arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        /* Only signal: the default netif handler runs on this same task and
         * esp_netif_* calls here would contend for its lock and deadlock boot. */
        xEventGroupSetBits(net->events, NET_CONNECTED_BIT);
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* Rate-limited: this fires every few seconds while an AP is flaky and
         * would otherwise evict every other diagnostic from the log ring. */
        static uint32_t last_log_s;
        const uint32_t now_s = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS / 1000);
        if (now_s - last_log_s >= 30) {
            last_log_s = now_s;
            ESP_LOGW(TAG, "Wi-Fi disconnected, retrying in background");
        }
        esp_wifi_connect();
        return;
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        net->local_addr = event->ip_info.ip;
        ESP_LOGI(TAG, "Wi-Fi got IP " IPSTR, IP2STR(&net->local_addr));
        xEventGroupSetBits(net->events, NET_GOT_IP_BIT);
    }
}

/* Bonjour publishes the Mac under <LocalHostName>.local, so the device never
 * needs a hard-coded address that breaks when DHCP changes it. */
static bool resolve_host(struct app_net *net, uint32_t timeout_ms)
{
    /* ESP-IDF's querier rejects names carrying the '.local' domain, so strip it
     * before the lookup while keeping the configured form readable. */
    char label[sizeof(net->host_name)];
    snprintf(label, sizeof(label), "%s", net->host_name);
    const size_t len = strlen(label);
    if (len > 6 && strcasecmp(label + len - 6, ".local") == 0) {
        label[len - 6] = '\0';
    }

    esp_ip4_addr_t addr = {0};
    const esp_err_t err = mdns_query_a(label, timeout_ms, &addr);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS lookup %s failed: %s", net->host_name, esp_err_to_name(err));
        return false;
    }
    net->host_addr = addr;
    ESP_LOGI(TAG, "mDNS %s -> " IPSTR, net->host_name, IP2STR(&addr));
    if (addr.addr == net->local_addr.addr) {
        /* Packets would loop back to the device itself. */
        ESP_LOGE(TAG, "host and device share " IPSTR "; fix the DHCP lease",
                 IP2STR(&addr));
        return false;
    }
    return true;
}

esp_err_t app_net_start(const app_net_config_t *config, app_net_handle_t *out_handle)
{
    if (config == NULL || out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_net *net = calloc(1, sizeof(*net));
    if (net == NULL) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(net->host_name, sizeof(net->host_name), "%s",
             config->host != NULL ? config->host : "");
    net->port = config->port;
    net->events = xEventGroupCreate();
    if (net->events == NULL) {
        free(net);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(err));
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(err));
    }

    wifi_config_t wifi = {0};
    snprintf((char *)wifi.sta.ssid, sizeof(wifi.sta.ssid), "%s",
             config->ssid != NULL ? config->ssid : "");
    snprintf((char *)wifi.sta.password, sizeof(wifi.sta.password), "%s",
             config->password != NULL ? config->password : "");
    wifi.sta.threshold.authmode = WIFI_AUTH_OPEN;

    /* Keep the handle even when the radio fails: the UI must stay usable. */
    net->netif = esp_netif_create_default_wifi_sta();
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (net->netif == NULL || esp_wifi_init(&init) != ESP_OK ||
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                            on_network_event, net, NULL) != ESP_OK ||
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            on_network_event, net, NULL) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &wifi) != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi bring-up failed; continuing offline");
        *out_handle = net;
        return ESP_OK;
    }


    if (esp_wifi_start() != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi start failed; continuing offline");
        *out_handle = net;
        return ESP_OK;
    }
    net->wifi_started = true;


#if CONFIG_DESKPET_USE_STATIC_IP
    /* The netif is up after association, so this is the first point where the
     * address is honoured and answered by ARP. Run it on our own task. */
    const EventBits_t connected = xEventGroupWaitBits(
        net->events, NET_CONNECTED_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
    ESP_LOGI(TAG, "static setup: connected_bit=%d", (connected & NET_CONNECTED_BIT) != 0);

    /* A failing stop usually just means DHCP never started; continue anyway. */
    const esp_err_t stop_err = esp_netif_dhcpc_stop(net->netif);
    ESP_LOGI(TAG, "static setup: dhcpc_stop=%s", esp_err_to_name(stop_err));

    esp_netif_ip_info_t ip_info = {0};
    ip_info.ip.addr = esp_ip4addr_aton(CONFIG_DESKPET_STATIC_IP);
    ip_info.netmask.addr = esp_ip4addr_aton(CONFIG_DESKPET_STATIC_NETMASK);
    ip_info.gw.addr = esp_ip4addr_aton(CONFIG_DESKPET_STATIC_GATEWAY);
    const esp_err_t set_err = esp_netif_set_ip_info(net->netif, &ip_info);
    ESP_LOGI(TAG, "static setup: set_ip_info=%s", esp_err_to_name(set_err));
    if (set_err == ESP_OK) {
        net->local_addr = ip_info.ip;
        ESP_LOGI(TAG, "static IP " IPSTR, IP2STR(&net->local_addr));
        xEventGroupSetBits(net->events, NET_GOT_IP_BIT);
    } else {
        ESP_LOGE(TAG, "static IP failed; restoring DHCP");
        esp_netif_dhcpc_start(net->netif);
    }
#endif

    const uint32_t budget = config->connect_timeout_ms ? config->connect_timeout_ms : 20000;
    const EventBits_t bits = xEventGroupWaitBits(net->events, NET_GOT_IP_BIT, pdFALSE,
                                                 pdFALSE, pdMS_TO_TICKS(budget));
    if ((bits & NET_GOT_IP_BIT) == 0) {
        ESP_LOGE(TAG, "no DHCP address within %ums", (unsigned)budget);
        *out_handle = net;
        return ESP_OK;
    }

    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed; host lookup unavailable");
        *out_handle = net;
        return ESP_OK;
    }
    net->ready = resolve_host(net, 5000);
    if (!net->ready && CONFIG_DESKPET_HOST_IP_FALLBACK[0] != '\0') {
        const esp_ip4_addr_t fallback = {
            .addr = esp_ip4addr_aton(CONFIG_DESKPET_HOST_IP_FALLBACK),
        };
        if (fallback.addr != 0 && fallback.addr != net->local_addr.addr) {
            net->host_addr = fallback;
            net->ready = true;
            ESP_LOGW(TAG, "mDNS failed; using fallback host " IPSTR,
                     IP2STR(&fallback));
        }
    }
    *out_handle = net;
    return ESP_OK;
}

bool app_net_is_ready(app_net_handle_t handle)
{
    return handle != NULL && handle->ready;
}

esp_err_t app_net_local_ip(app_net_handle_t handle, char *out, size_t capacity)
{
    if (handle == NULL || out == NULL || capacity < 16) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(out, capacity, IPSTR, IP2STR(&handle->local_addr));
    return ESP_OK;
}

esp_err_t app_net_host_ip(app_net_handle_t handle, char *out, size_t capacity)
{
    if (handle == NULL || out == NULL || capacity < 16) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(out, capacity, IPSTR, IP2STR(&handle->host_addr));
    return ESP_OK;
}


/* esp_http_client_perform() reads and discards the response body, so callers
 * would always see an empty buffer. Open/fetch/read keeps it available. */
static esp_err_t exchange(esp_http_client_handle_t client, const char *post,
                          size_t post_len, char *body, size_t capacity,
                          int *out_status)
{
    esp_err_t err = esp_http_client_open(client, post != NULL ? (int)post_len : 0);
    if (err != ESP_OK) {
        return err;
    }
    if (post != NULL && post_len > 0) {
        if (esp_http_client_write(client, post, (int)post_len) < 0) {
            esp_http_client_close(client);
            return ESP_FAIL;
        }
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        esp_http_client_close(client);
        return ESP_FAIL;
    }
    *out_status = esp_http_client_get_status_code(client);
    if (body != NULL && capacity > 1) {
        int total = 0;
        while ((size_t)total < capacity - 1) {
            const int read = esp_http_client_read(client, body + total,
                                                  (int)(capacity - 1 - (size_t)total));
            if (read <= 0) {
                break;
            }
            total += read;
        }
        body[total] = '\0';
    }
    esp_http_client_close(client);
    return ESP_OK;
}

static esp_err_t request(app_net_handle_t handle, bool post, const char *path,
                         const char *json, char *body, size_t capacity,
                         int *out_status)
{
    if (handle == NULL || path == NULL || out_status == NULL || !handle->ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (body != NULL && capacity > 0) {
        body[0] = '\0';
    }

    char url[192];
    snprintf(url, sizeof(url), "http://" IPSTR ":%u%s",
             IP2STR(&handle->host_addr), (unsigned)handle->port, path);

    const esp_http_client_config_t cfg = {
        .url = url,
        .method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = 15000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (json != NULL) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, json, (int)strlen(json));
    }

    esp_err_t err = exchange(client, post ? json : NULL,
                             post && json != NULL ? strlen(json) : 0,
                             body, capacity, out_status);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "%s %s -> %d (%u bytes)", post ? "POST" : "GET", path,
                 *out_status, body != NULL ? (unsigned)strlen(body) : 0u);
    } else {
        ESP_LOGW(TAG, "%s %s failed: %s", post ? "POST" : "GET", path,
                 esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return err;
}

esp_err_t app_net_post_raw(app_net_handle_t handle, const char *path,
                           const char *content_type, const void *data,
                           size_t length, char *body, size_t capacity,
                           int *out_status)
{
    if (handle == NULL || path == NULL || data == NULL || out_status == NULL ||
        !handle->ready) {
        return ESP_ERR_INVALID_STATE;
    }
    char url[192];
    snprintf(url, sizeof(url), "http://" IPSTR ":%u%s", IP2STR(&handle->host_addr),
             (unsigned)handle->port, path);

    const esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 45000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(client, "Content-Type", content_type);
    esp_http_client_set_post_field(client, data, (int)length);

    esp_err_t err = exchange(client, data, length, body, capacity, out_status);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "POST %s (%u bytes) -> %d (%u back)", path, (unsigned)length,
                 *out_status, body != NULL ? (unsigned)strlen(body) : 0u);
    } else {
        ESP_LOGW(TAG, "POST %s failed: %s", path, esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return err;
}

esp_err_t app_net_post_json(app_net_handle_t handle, const char *path,
                            const char *json, char *body, size_t capacity,
                            int *out_status)
{
    return request(handle, true, path, json, body, capacity, out_status);
}

esp_err_t app_net_get(app_net_handle_t handle, const char *path,
                      char *body, size_t capacity, int *out_status)
{
    return request(handle, false, path, NULL, body, capacity, out_status);
}

esp_err_t app_net_stop(app_net_handle_t *handle)
{
    if (handle == NULL || *handle == NULL) {
        return ESP_OK;
    }
    struct app_net *net = *handle;
    if (net->wifi_started) {
        esp_wifi_stop();
        esp_wifi_deinit();
    }
    if (net->events != NULL) {
        vEventGroupDelete(net->events);
    }
    free(net);
    *handle = NULL;
    return ESP_OK;
}
