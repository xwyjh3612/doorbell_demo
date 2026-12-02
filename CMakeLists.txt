# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

# include($ENV{ADF_PATH}/CMakeLists.txt)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

if("${IDF_TARGET}" STREQUAL "esp32p4")
    set(EXTRA_COMPONENT_DIRS "$ENV{IDF_PATH}/examples/ethernet/basic/components/ethernet_init")
endif()

list(APPEND EXTRA_COMPONENT_DIRS "./components")

list(APPEND EXTRA_COMPONENT_DIRS "./common")

project(doorbell_demo)

include(tools/cmake/esp_capture_afe_lifetime.cmake)

if(CONFIG_VOICE_HELP_KEYWORD_PREVIEW)
    # Keep speech prompts out of the call AFE's default "model" partition.
    idf_component_get_property(sr_root espressif__esp-sr COMPONENT_DIR)
    idf_build_get_property(preview_sdkconfig SDKCONFIG)
    idf_build_get_property(preview_python PYTHON)
    set(sos_models "${CMAKE_BINARY_DIR}/srmodels/srmodels.bin")
    add_custom_command(OUTPUT "${sos_models}"
        COMMAND "${preview_python}" "${sr_root}/model/movemodel.py"
            -d1 "${preview_sdkconfig}" -d2 "${sr_root}" -d3 "${CMAKE_BINARY_DIR}"
        DEPENDS "${preview_sdkconfig}" "${sr_root}/model/movemodel.py" "${sr_root}/model/pack_model.py"
        COMMENT "Packing offline SOS recognition model" VERBATIM)
    add_custom_target(sos_model_image ALL DEPENDS "${sos_models}")
    add_dependencies(flash sos_model_image)
    esptool_py_flash_to_partition(flash "sos_model" "${sos_models}")
endif()

# Add compiler flags to ignore certain warnings for main component
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-error")

idf_build_set_property(COMPONENT_LIBS 
    esp_ml307           # 你的4G组件放在最前面
    esp_peer            # 然后是esp_peer组件
    main         # 主程序
    # 其他组件按需添加...
    CACHE INTERNAL ""
)
