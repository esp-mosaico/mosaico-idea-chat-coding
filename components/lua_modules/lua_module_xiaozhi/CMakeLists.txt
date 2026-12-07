idf_component_register(SRCS "src/xiaozhi_settings.c" INCLUDE_DIRS "src"
    REQUIRES settings claw_utils claw_lua_runtime agent_host lua_module_im lua_module_app
    PRIV_REQUIRES audio_hub esp_http_client esp_event esp_timer esp_hw_support esp_app_format esp_wifi esp_netif
                  nvs_flash lwip mbedtls)
if(CONFIG_APP_XIAOZHI)
    target_sources(${COMPONENT_LIB} PRIVATE
        src/claw_xiaozhi_service.c src/xiaozhi_bootstrap.c src/xiaozhi_transport.c
        src/xiaozhi_audio.c src/xiaozhi_scripts.c src/xiaozhi_script_store.c src/xiaozhi_tools.c src/xiaozhi_tasks.c src/xiaozhi_sessions.c
        src/xiaozhi_chat.c src/xiaozhi_apps.c src/lua_module_xiaozhi.c)
endif()

if(CONFIG_APP_XIAOZHI_WAKE_WORD)
    # Keep the model with the firmware through OTA. No separate model partition.
    idf_component_get_property(sr_dir espressif__esp-sr COMPONENT_DIR)
    separate_arguments(models UNIX_COMMAND "${CONFIG_APP_XIAOZHI_WAKE_MODELS}")
    list(LENGTH models model_count)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE XZ_WAKE_MODEL_COUNT=${model_count})
    set(staging "${CMAKE_CURRENT_BINARY_DIR}/wake_model")
    set(packed "${CMAKE_CURRENT_BINARY_DIR}/xiaozhi_wn.bin")
    set(packer "${sr_dir}/model/pack_model.py")
    foreach(model IN LISTS models)
        set(dir "${sr_dir}/model/wakenet_model/${model}")
        list(APPEND copy_models COMMAND ${CMAKE_COMMAND} -E copy_directory "${dir}" "${staging}/${model}")
        list(APPEND model_files "${dir}/wn9_data" "${dir}/wn9_index" "${dir}/_MODEL_INFO_")
    endforeach()
    set(compressor "${CMAKE_CURRENT_SOURCE_DIR}/compress_wake.py")
    add_custom_command(OUTPUT "${packed}"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${staging}"
        ${copy_models}
        COMMAND "${PYTHON}" "${packer}" -m "${staging}" -o "${staging}/models.bin"
        COMMAND "${PYTHON}" "${compressor}" "${staging}/models.bin" "${packed}"
        DEPENDS "${packer}" "${compressor}" ${model_files}
        VERBATIM)
    target_add_binary_data(${COMPONENT_LIB} "${packed}" BINARY ALIGN 16)
    target_add_binary_data(${COMPONENT_LIB} "src/wo_zai.p3" BINARY)
    target_sources(${COMPONENT_LIB} PRIVATE src/xiaozhi_wake.c)
endif()
