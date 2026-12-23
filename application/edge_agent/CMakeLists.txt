cmake_minimum_required(VERSION 3.16)

include("${CMAKE_SOURCE_DIR}/tools/cmake/selected_board.cmake")
include("${CMAKE_SOURCE_DIR}/tools/cmake/board_lua_modules.cmake")
include("${CMAKE_SOURCE_DIR}/tools/cmake/flash_partition_defaults.cmake")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Optional board hooks: project.cmake runs before project(), project_after.cmake at the end.
if(EDGE_AGENT_BOARD_PATH AND EXISTS "${EDGE_AGENT_BOARD_PATH}/project.cmake")
    include("${EDGE_AGENT_BOARD_PATH}/project.cmake")
endif()
include("${CMAKE_SOURCE_DIR}/../../tools/cmake/firmware_version.cmake")
project(edge_agent)

set(EDGE_AGENT_FATFS_IMAGE_ROOT "${CMAKE_SOURCE_DIR}/fatfs_image")
set(EDGE_AGENT_FATFS_SOURCE_ROOT "${EDGE_AGENT_FATFS_IMAGE_ROOT}/storage")
set(EDGE_AGENT_FATFS_BUILD_ROOT "${CMAKE_BINARY_DIR}/fatfs_image")
set(EDGE_AGENT_FATFS_SYSTEM_SOURCE_ROOT "${EDGE_AGENT_FATFS_IMAGE_ROOT}/system")
set(EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT "${CMAKE_BINARY_DIR}/system_fs_image")
set(EDGE_AGENT_BOARD_FATFS_SYSTEM_COPY_COMMANDS "")
if(EDGE_AGENT_BOARD_PATH)
    set(EDGE_AGENT_BOARD_FATFS_SOURCE_ROOT "${EDGE_AGENT_BOARD_PATH}/fatfs_image")
    if(EXISTS "${EDGE_AGENT_BOARD_FATFS_SOURCE_ROOT}")
        list(APPEND EDGE_AGENT_BOARD_FATFS_SYSTEM_COPY_COMMANDS
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                    "${EDGE_AGENT_BOARD_FATFS_SOURCE_ROOT}"
                    "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}")
    endif()
endif()

if(EDGE_AGENT_USE_NAND_STORAGE)
    # DATA is populated from recovery seeds on first boot and after reset.
    list(APPEND EDGE_AGENT_BOARD_FATFS_SYSTEM_COPY_COMMANDS
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${EDGE_AGENT_FATFS_SOURCE_ROOT}"
                "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}/.recovery")
else()
    add_custom_target(edge_agent_prepare_fatfs_image ALL
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${EDGE_AGENT_FATFS_BUILD_ROOT}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${EDGE_AGENT_FATFS_SOURCE_ROOT}"
                "${EDGE_AGENT_FATFS_BUILD_ROOT}"
        VERBATIM
    )
endif()

if(NOT CONFIG_APP_SYSTEM_UI_ENABLE OR NOT CONFIG_CLAW_IM_WECHAT OR NOT CONFIG_APP_LUA_MODULE_WIFI
   OR NOT CONFIG_APP_LUA_MODULE_LVGL OR NOT CONFIG_APP_LUA_MODULE_SYSTEM)
    list(APPEND EDGE_AGENT_BOARD_FATFS_SYSTEM_COPY_COMMANDS
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}/apps/wechat")
endif()

# Prepare the read-only system partition build tree: mirror the source
# system_fs_image/ into a build-side staging dir that skill/lua syncs
# can also write into before it is packed.
add_custom_target(edge_agent_prepare_system_fs_image ALL
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${EDGE_AGENT_FATFS_SYSTEM_SOURCE_ROOT}"
            "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}"
    ${EDGE_AGENT_BOARD_FATFS_SYSTEM_COPY_COMMANDS}
    VERBATIM
)

if(EDGE_AGENT_USE_NAND_STORAGE)
    littlefs_create_partition_image(system "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}" FLASH_IN_PROJECT)
    set(edge_agent_system_image_target littlefs_system_bin)
else()
    fatfs_create_rawflash_image(system "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}" FLASH_IN_PROJECT)
    fatfs_create_spiflash_image(storage "${EDGE_AGENT_FATFS_BUILD_ROOT}" FLASH_IN_PROJECT)
    add_dependencies(fatfs_storage_bin edge_agent_prepare_fatfs_image)
    set(edge_agent_system_image_target fatfs_system_bin)
endif()

# Skill / Lua resources are now baked into the read-only system partition
# so storage can be reformatted at runtime without losing them.
skill_builder_configure_skill_sync(
    TARGET ${edge_agent_system_image_target}
    SKILL_OUTPUT_DIR "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}/skills"
)

lua_module_builder_configure_builtin_lua_sync(
    TARGET ${edge_agent_system_image_target}
    BUILTIN_OUTPUT_DIR "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}/scripts/builtin"
    SYSTEM_OUTPUT_DIR "${EDGE_AGENT_FATFS_SYSTEM_BUILD_ROOT}"
)

add_dependencies(skill_builder_sync_skills edge_agent_prepare_system_fs_image)
add_dependencies(lua_module_builder_sync_builtin_scripts edge_agent_prepare_system_fs_image)
add_dependencies(lua_module_builder_sync_docs edge_agent_prepare_system_fs_image)
add_dependencies(${edge_agent_system_image_target} edge_agent_prepare_system_fs_image)

if(EDGE_AGENT_BOARD_PATH AND EXISTS "${EDGE_AGENT_BOARD_PATH}/project_after.cmake")
    include("${EDGE_AGENT_BOARD_PATH}/project_after.cmake")
endif()
