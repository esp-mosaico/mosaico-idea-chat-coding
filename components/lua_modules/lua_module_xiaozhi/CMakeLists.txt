idf_component_register(SRCS "src/xiaozhi_settings.c" INCLUDE_DIRS "src"
    REQUIRES settings claw_utils claw_lua_runtime lua_module_router
    PRIV_REQUIRES audio_hub esp_http_client esp_event esp_timer esp_hw_support esp_app_format esp_wifi esp_netif
                  nvs_flash lwip mbedtls)
if(CONFIG_APP_XIAOZHI)
    target_sources(${COMPONENT_LIB} PRIVATE
        src/claw_xiaozhi_service.c src/xiaozhi_bootstrap.c src/xiaozhi_transport.c
        src/xiaozhi_audio.c src/xiaozhi_catalog.c src/xiaozhi_tools.c src/xiaozhi_tasks.c
        src/xiaozhi_chat.c src/lua_module_xiaozhi.c)
endif()

if(CONFIG_APP_XIAOZHI_EVAL)
    target_sources(${COMPONENT_LIB} PRIVATE src/xiaozhi_eval.c)
    target_add_binary_data(${COMPONENT_LIB} "src/xiaozhi_eval_apps.json" TEXT)
endif()

if(CONFIG_APP_XIAOZHI_WAKE_WORD)
    # Keep the model with the firmware through OTA. No separate model partition.
    idf_component_get_property(sr_dir espressif__esp-sr COMPONENT_DIR)
    set(model "${CONFIG_APP_XIAOZHI_WAKE_MODEL}")
    set(model_dir "${sr_dir}/model/wakenet_model/${model}")
    set(staging "${CMAKE_CURRENT_BINARY_DIR}/wake_model")
    set(packed "${CMAKE_CURRENT_BINARY_DIR}/xiaozhi_wn.bin")
    set(packer "${sr_dir}/model/pack_model.py")
    add_custom_command(OUTPUT "${packed}"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${staging}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${model_dir}" "${staging}/${model}"
        COMMAND "${PYTHON}" "${packer}" -m "${staging}" -o "${packed}"
        DEPENDS "${packer}" "${model_dir}/wn9_data" "${model_dir}/wn9_index" "${model_dir}/_MODEL_INFO_"
        VERBATIM)
    target_add_binary_data(${COMPONENT_LIB} "${packed}" BINARY ALIGN 16)
    target_add_binary_data(${COMPONENT_LIB} "src/wo_zai.p3" BINARY)
    target_sources(${COMPONENT_LIB} PRIVATE src/xiaozhi_wake.c)
endif()
