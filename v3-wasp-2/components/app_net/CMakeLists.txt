idf_component_register(SRCS "app_net.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config
    PRIV_REQUIRES esp_wifi esp_event esp_netif esp_http_client esp-tls esp_timer
        mbedtls espressif__cjson log)
