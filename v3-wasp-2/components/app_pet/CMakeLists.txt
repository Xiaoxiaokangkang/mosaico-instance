idf_component_register(SRCS "app_pet.c"
    INCLUDE_DIRS "include"
    REQUIRES esp-gsp app_voice
    PRIV_REQUIRES app_net app_camera app_led)

# The Mosaico helper does not forward DYNAMIC_FONT, so call ESP-GSP directly and
# repeat its ui_apps packaging. The outline font is embedded in the application
# image; the deployable bundle stays in the 1 MiB ui_apps partition.
set(gsp_bundle_symbol bundle)
gsp_add_bundle(${COMPONENT_LIB}
    SCENES "ui/main.json"
    PIXEL_FORMAT rgb565
    DEPLOYABLE
    SYMBOL ${gsp_bundle_symbol}
    DYNAMIC_FONT "ui/fonts/NotoSansSC-Pet.ttf"
    # A captured 480x480 RGB565 photo needs ~450 KiB decoded; the authored
    # images alone would derive a much smaller cache and reject it.
    IMAGE_CACHE_BYTES 1048576)

# The bundle is consumed from ui_apps, so keep the generated embed assembly as an
# artifact instead of compiling a second copy into the application.
set(gsp_bundle_dir
    "${CMAKE_CURRENT_BINARY_DIR}/gsp_gen_${gsp_bundle_symbol}")
set(gsp_bundle_path
    "${gsp_bundle_dir}/${gsp_bundle_symbol}.gspb")
set(gsp_embed_source
    "${gsp_bundle_dir}/${gsp_bundle_symbol}_embed.S")
if(NOT EXISTS "${gsp_embed_source}")
    message(FATAL_ERROR
        "ESP-GSP did not generate the expected embed source: "
        "${gsp_embed_source}")
endif()
set_source_files_properties("${gsp_embed_source}"
    PROPERTIES HEADER_FILE_ONLY TRUE)

partition_table_get_partition_info(ui_apps_size
    "--partition-name ui_apps" "size")
if(NOT ui_apps_size)
    message(FATAL_ERROR "The ui_apps partition is missing from partitions.csv")
endif()

idf_build_get_property(build_python PYTHON)
set(ui_apps_image "${CMAKE_BINARY_DIR}/ui_apps.bin")
set(ui_apps_packer
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/tools/pack_gsp_partition.py")
add_custom_command(
    OUTPUT "${ui_apps_image}"
    COMMAND "${build_python}" "${ui_apps_packer}"
        --bundle "${gsp_bundle_path}"
        --output "${ui_apps_image}"
        --max-size "${ui_apps_size}"
    DEPENDS "${gsp_bundle_path}" "${ui_apps_packer}"
    COMMENT "Packing deployable GSPB into ui_apps.bin"
    VERBATIM)
add_custom_target(gsp-ui-apps-image ALL DEPENDS "${ui_apps_image}")

set_property(GLOBAL PROPERTY MOSAICO_SYSTEM_UPDATE_UI_APPS_IMAGE
    "${ui_apps_image}")
set_property(GLOBAL PROPERTY MOSAICO_SYSTEM_UPDATE_UI_APPS_TARGET
    gsp-ui-apps-image)
