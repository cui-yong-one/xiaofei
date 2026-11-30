# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Add this line to disable the specific warning
add_compile_options(-Wno-missing-field-initializers)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)

set(PROJECT_VER "2.5.2")
project(xiaozhi)

# The Emote component also bundles Nayuki QR. Keep LVGL's copy namespaced.
if(CONFIG_LV_USE_QRCODE)
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
    foreach(symbol IN ITEMS calcSegmentBufferSize encodeBinary encodeSegments
            encodeSegmentsAdvanced encodeText getModule getSize isAlphanumeric
            isNumeric makeAlphanumeric makeBytes makeEci makeNumeric)
        target_compile_definitions(${lvgl_lib} PRIVATE qrcodegen_${symbol}=lv_qrcodegen_${symbol})
    endforeach()
endif()
