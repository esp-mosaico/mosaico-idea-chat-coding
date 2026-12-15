idf_component_register(
    SRCS
        "app_config.c"
        "app_config_catalog.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        settings
        wifi_manager
        lua_module_time
    PRIV_REQUIRES
        agent_host
        lua_module_im
        lua_module_web_search
        lua_module_http
        lua_module_scheduler
        lua_module_mcp_server
        lua_module_pkg
        lua_module_xiaozhi
        claw_utils
        esp_timer
        freertos
)

idf_component_optional_requires(PRIVATE system_ui)
