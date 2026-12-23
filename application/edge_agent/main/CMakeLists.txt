set(edge_agent_main_component_args SRC_DIRS "." INCLUDE_DIRS ".")
if(EDGE_AGENT_BOARD_LUA_COMPONENTS)
    list(APPEND edge_agent_main_component_args PRIV_REQUIRES ${EDGE_AGENT_BOARD_LUA_COMPONENTS})
endif()

idf_component_register(${edge_agent_main_component_args})
target_sources(${COMPONENT_LIB} PRIVATE "${EDGE_AGENT_BOARD_LUA_REGISTRY_SOURCE}")

if(CONFIG_APP_MCP_SERVER)
    target_add_binary_data(${COMPONENT_LIB} "app_mcp_probe.lua" TEXT)
    # Refresh even when HEAD changes without a CMake reconfigure.
    set(MCP_CLOUD_REVISION "" CACHE STRING "Published development repository commit (full SHA)")
    add_custom_target(edge_agent_mcp_revision
        COMMAND ${CMAKE_COMMAND} "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/app_mcp_revision.h"
                "-DCLOUD=${MCP_CLOUD_REVISION}" -P "${CMAKE_CURRENT_SOURCE_DIR}/mcp_revision.cmake"
        BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/app_mcp_revision.h"
        VERBATIM)
    add_dependencies(${COMPONENT_LIB} edge_agent_mcp_revision)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()
