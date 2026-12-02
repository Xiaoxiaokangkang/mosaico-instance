idf_component_register(SRCS "app_pet.c"
    INCLUDE_DIRS "include"
    REQUIRES esp-gsp
    EMBED_FILES "ui/fonts/PetSans.ttf")

include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "ui/main.json")

# The blob is passed through esp_gsp_config_t::ttf at runtime, so the FreeType
# provider must be linked explicitly (DYNAMIC_FONT only covers the embed route).
gsp_enable_freetype()

# The generated bundle headers (bundle_gsp.h, scene0/*) live in the build tree;
# export them so sibling components can drive the same UI.
target_include_directories(${COMPONENT_LIB} PUBLIC
    "${CMAKE_CURRENT_BINARY_DIR}/gsp_gen_bundle")
