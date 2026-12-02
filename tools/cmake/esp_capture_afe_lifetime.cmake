# esp_capture 0.7 allocates an AFE configuration on every start. ESP-SR
# copies it in create_from_config; release it after that call (or on failure).
# Build a corrected copy without editing Component Manager's cache.
idf_component_get_property(capture_lib espressif__esp_capture COMPONENT_LIB)
idf_component_get_property(capture_dir espressif__esp_capture COMPONENT_DIR)
set(capture_afe_source "${capture_dir}/impl/capture_audio_src/capture_audio_aec_src.c")
get_target_property(capture_sources ${capture_lib} SOURCES)
if(capture_afe_source IN_LIST capture_sources)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${capture_afe_source}")
    file(READ "${capture_afe_source}" capture_afe_text)
    set(afe_init [=[    esp_capture_err_t ret = ESP_CAPTURE_ERR_OK;
    do {
        src->models = esp_srmodel_init("model");]=])
    set(afe_init_fixed [=[    esp_capture_err_t ret = ESP_CAPTURE_ERR_OK;
    afe_config_t *afe_config = NULL;
    do {
        src->models = esp_srmodel_init("model");]=])
    set(afe_alloc [=[        afe_config_t *afe_config = afe_config_init(src->mic_layout, src->models, AFE_TYPE_SR, AFE_MODE_LOW_COST);]=])
    set(afe_alloc_fixed [=[        afe_config = afe_config_init(src->mic_layout, src->models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
        if (afe_config == NULL) {
            ret = ESP_CAPTURE_ERR_NO_MEM;
            break;
        }]=])
    set(afe_return [=[    } while (0);
    return ret;
}

static esp_capture_err_t open_afe(]=])
    set(afe_return_fixed [=[    } while (0);
    if (afe_config != NULL) {
        afe_config_free(afe_config);
    }
    return ret;
}

static esp_capture_err_t open_afe(]=])
    foreach(snippet IN ITEMS afe_init afe_alloc afe_return)
        string(FIND "${capture_afe_text}" "${${snippet}}" match)
        if(match EQUAL -1)
            message(FATAL_ERROR "esp_capture AFE implementation changed; review the configuration lifetime patch")
        endif()
        string(REPLACE "${${snippet}}" "${${snippet}_fixed}" capture_afe_text "${capture_afe_text}")
    endforeach()
    set(capture_afe_fixed "${CMAKE_CURRENT_BINARY_DIR}/patches/capture_audio_aec_src.c")
    file(CONFIGURE OUTPUT "${capture_afe_fixed}" CONTENT "${capture_afe_text}" @ONLY)
    list(REMOVE_ITEM capture_sources "${capture_afe_source}")
    list(APPEND capture_sources "${capture_afe_fixed}")
    set_property(TARGET ${capture_lib} PROPERTY SOURCES "${capture_sources}")
endif()
