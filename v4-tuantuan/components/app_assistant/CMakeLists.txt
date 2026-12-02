idf_component_register(SRCS "app_assistant.c"
    INCLUDE_DIRS "include"
    REQUIRES app_pet app_net esp-gsp espressif__cjson espressif__esp_new_jpeg
    PRIV_REQUIRES esp-mosaico-bsp mosaico_module_interact mosaico_module_camera esp_codec_dev
                 freertos log)
