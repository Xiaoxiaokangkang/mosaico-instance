idf_component_register(SRCS "app_voice.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp-mosaico-bsp esp-sr esp_codec_dev esp_partition log
        freertos esp_driver_i2s)
