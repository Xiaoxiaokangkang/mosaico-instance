cmake_minimum_required(VERSION 3.16)
# Dependencies live in ./submodule/ — init with:
#   cd mosaico-instance && git submodule update --init --recursive
set(MOSAICO_UTILS_ROOT "${CMAKE_CURRENT_LIST_DIR}/submodule/esp-mosaico-utils")
set(MOSAICO_BSP_ROOT "${CMAKE_CURRENT_LIST_DIR}/submodule/esp-mosaico-bsp")
if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
endif()
if(NOT SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.application.defaults")
endif()
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_compiler.cmake")
list(APPEND EXTRA_COMPONENT_DIRS
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_app_recovery"
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_gsp_bundle"
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_gsp_iris")
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/mosaico_idf_project.cmake")
# Keep the bootloader inside its fixed 24 KiB window; this file must load after
# the recovery adapter's defaults appended by mosaico_application.cmake.
list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.bootloader")
project(voice_pet2 VERSION 1.0.0)

# esp-sr packs the selected wake word and command models into srmodels.bin and
# flashes it to the "model" partition. System Update must ship the same image,
# otherwise the device keeps an empty model partition after installation.
if(TARGET srmodels_bin)
    set_property(GLOBAL PROPERTY MOSAICO_SYSTEM_UPDATE_DATA_LABELS model)
    set_property(GLOBAL PROPERTY MOSAICO_SYSTEM_UPDATE_DATA_model_IMAGE
        "${CMAKE_BINARY_DIR}/srmodels/srmodels.bin")
    set_property(GLOBAL PROPERTY MOSAICO_SYSTEM_UPDATE_DATA_model_TARGET
        srmodels_bin)
else()
    message(WARNING
        "esp-sr srmodels_bin target missing; the model partition will not be updated")
endif()

include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/system_update.cmake")
