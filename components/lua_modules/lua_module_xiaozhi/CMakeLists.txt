idf_component_register(SRCS "src/xiaozhi_settings.c" INCLUDE_DIRS "src"
    REQUIRES settings claw_utils claw_lua_runtime agent_host lua_module_im
    PRIV_REQUIRES audio_hub esp_http_client esp_event esp_timer esp_hw_support esp_app_format esp_wifi esp_netif
                  nvs_flash lwip mbedtls)
if(CONFIG_APP_XIAOZHI)
    target_sources(${COMPONENT_LIB} PRIVATE
        src/claw_xiaozhi_service.c src/xiaozhi_bootstrap.c src/xiaozhi_transport.c
        src/xiaozhi_audio.c src/xiaozhi_scripts.c src/xiaozhi_tools.c src/xiaozhi_tasks.c src/xiaozhi_sessions.c
        src/xiaozhi_chat.c src/lua_module_xiaozhi.c)
endif()
