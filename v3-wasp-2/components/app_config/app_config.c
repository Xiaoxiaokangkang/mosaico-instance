// SPDX-License-Identifier: Apache-2.0
#include "app_config.h"

#include <stdbool.h>
#include <string.h>

#include "mbedtls/platform_util.h"
#include "mosaico_shared.h"
#include "nvs.h"

#define LLM_DEFAULT_BASE "https://api.deepseek.com"
#define LLM_DEFAULT_MODEL "deepseek-chat"

static bool password_valid(const char *password)
{
    const size_t length = strlen(password);
    if (length == 0) {
        return true; /* A saved empty password represents an open network. */
    }
    if (length < 8 || length > 64) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)password[i];
        if (length == 64) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                    (c >= 'A' && c <= 'F'))) {
                return false;
            }
        } else if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

static bool printable_token_valid(const char *value, size_t max_length)
{
    const size_t length = strlen(value);
    if (length == 0 || length > max_length) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const unsigned char c = (unsigned char)value[i];
        if (c < 0x21 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

static bool api_base_valid(char *value)
{
    /* Only TLS endpoints are accepted; drop a trailing slash for URL joining. */
    static const char prefix[] = "https://";
    size_t length = strlen(value);
    if (length <= strlen(prefix) ||
        strncmp(value, prefix, strlen(prefix)) != 0) {
        return false;
    }
    if (!printable_token_valid(value, 128)) {
        return false;
    }
    while (length > 0 && value[length - 1] == '/') {
        value[--length] = '\0';
    }
    return length > strlen(prefix);
}

esp_err_t app_config_load_wifi(app_config_wifi_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    mbedtls_platform_zeroize(out, sizeof(*out));
    esp_err_t err = mosaico_shared_get("wifi_ssid", out->ssid, sizeof(out->ssid));
    if (err == ESP_OK) {
        err = mosaico_shared_get("wifi_password", out->password, sizeof(out->password));
    }
    if (err == ESP_OK && (!out->ssid[0] || !password_valid(out->password))) {
        err = ESP_ERR_INVALID_ARG;
    }
    if (err != ESP_OK) {
        /* Never expose a partial pair or retain credentials from a prior read. */
        mbedtls_platform_zeroize(out, sizeof(*out));
    }
    return err;
}

esp_err_t app_config_load_llm(app_config_llm_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    mbedtls_platform_zeroize(out, sizeof(*out));
    esp_err_t err = mosaico_shared_get("llm_api_key", out->api_key,
                                       sizeof(out->api_key));
    if (err == ESP_OK && !printable_token_valid(out->api_key, 256)) {
        err = ESP_ERR_INVALID_ARG;
    }
    if (err == ESP_OK) {
        err = mosaico_shared_get("llm_api_base", out->api_base,
                                 sizeof(out->api_base));
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            strlcpy(out->api_base, LLM_DEFAULT_BASE, sizeof(out->api_base));
            err = ESP_OK;
        } else if (err == ESP_OK && !api_base_valid(out->api_base)) {
            err = ESP_ERR_INVALID_ARG;
        }
    }
    if (err == ESP_OK) {
        err = mosaico_shared_get("llm_model", out->model, sizeof(out->model));
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            strlcpy(out->model, LLM_DEFAULT_MODEL, sizeof(out->model));
            err = ESP_OK;
        } else if (err == ESP_OK && !printable_token_valid(out->model, 64)) {
            err = ESP_ERR_INVALID_ARG;
        }
    }
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(out, sizeof(*out));
    }
    return err;
}
