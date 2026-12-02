// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque network service: Wi-Fi station + mDNS host resolution + HTTP. */
typedef struct app_net *app_net_handle_t;

typedef struct {
    const char *ssid;      /**< Shared Vibe Mode credentials; may be empty. */
    const char *password;  /**< Empty string means an open network. */
    const char *host;      /**< mDNS name of the host service, e.g. "mac.local". */
    uint16_t port;         /**< Host service TCP port. */
    uint32_t connect_timeout_ms; /**< Wi-Fi association + DHCP budget. */
} app_net_config_t;

/** Start the station and resolve the host name. Non-fatal on Wi-Fi failure:
 *  the handle stays valid and app_net_is_ready() reports false so the UI can
 *  keep working. Returns ESP_OK unless allocation/init fails. */
esp_err_t app_net_start(const app_net_config_t *config, app_net_handle_t *out_handle);

/** True once Wi-Fi has an address and the host name resolved to an IPv4. */
bool app_net_is_ready(app_net_handle_t handle);

/** Copy the device's own IPv4 as "a.b.c.d" (diagnostics). */
esp_err_t app_net_local_ip(app_net_handle_t handle, char *out, size_t capacity);

/** Copy the resolved host IPv4 as "a.b.c.d" (diagnostics). */
esp_err_t app_net_host_ip(app_net_handle_t handle, char *out, size_t capacity);

/** POST a JSON body and copy up to capacity-1 bytes of the response.
 *  Caller owns body; *out_status receives the HTTP status (or 0 on failure). */
esp_err_t app_net_post_json(app_net_handle_t handle, const char *path,
                            const char *json, char *body, size_t capacity,
                            int *out_status);

/** POST raw bytes with the given content type (the host service parses the
 *  body directly, e.g. audio/wav for /v1/listen). Response handling matches
 *  app_net_post_json; callers keep clips small (<= 256 KB). */
esp_err_t app_net_post_raw(app_net_handle_t handle, const char *path,
                           const char *content_type, const void *data,
                           size_t length, char *body, size_t capacity,
                           int *out_status);

/** GET a path; same buffer contract as app_net_post_json. */
esp_err_t app_net_get(app_net_handle_t handle, const char *path,
                      char *body, size_t capacity, int *out_status);

/** Stop networking and release the handle. */
esp_err_t app_net_stop(app_net_handle_t *handle);

#ifdef __cplusplus
}
#endif
