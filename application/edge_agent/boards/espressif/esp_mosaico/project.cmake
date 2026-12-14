# Included after IDF project.cmake and before project(); only for esp_mosaico.
set(MOSAICO_UTILS_ROOT "${CMAKE_CURRENT_LIST_DIR}/.deps/esp-mosaico-utils")
set(MOSAICO_BSP_ROOT "${CMAKE_CURRENT_LIST_DIR}/.deps/esp-mosaico-bsp")
if(NOT EXISTS "${MOSAICO_UTILS_ROOT}/mosaico-tools/product_contract.json" OR
   NOT EXISTS "${MOSAICO_BSP_ROOT}/components/mosaico_nand_storage/CMakeLists.txt")
    message(FATAL_ERROR "Run python3 boards/espressif/esp_mosaico/mosaico.py setup before building Mosaico")
endif()
set(mosaico_lock_file "${CMAKE_CURRENT_LIST_DIR}/utils.lock.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${mosaico_lock_file}" "${MOSAICO_BSP_ROOT}/.git/HEAD")
file(READ "${mosaico_lock_file}" mosaico_lock)
string(JSON mosaico_bsp_commit GET "${mosaico_lock}" bsp commit)
find_package(Git REQUIRED)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${MOSAICO_BSP_ROOT}" rev-parse HEAD
    RESULT_VARIABLE mosaico_bsp_status OUTPUT_VARIABLE mosaico_bsp_head
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT mosaico_bsp_status STREQUAL "0" OR NOT mosaico_bsp_head STREQUAL mosaico_bsp_commit)
    message(FATAL_ERROR "ESP-Mosaico BSP must be at ${mosaico_bsp_commit}. Run python3 boards/espressif/esp_mosaico/mosaico.py setup")
endif()
# Adds the Mosaico application sdkconfig contract and esp_mosaico_boot.
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/mosaico_application.cmake")
# Board values (e.g. the smaller bootloader log level) must win over the contract defaults.
list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.board")
set(EDGE_AGENT_USE_NAND_STORAGE ON)
list(APPEND EXTRA_COMPONENT_DIRS
    "${MOSAICO_BSP_ROOT}/components/mosaico_nand_storage"
    "${MOSAICO_UTILS_ROOT}/ESP-Iris/components/esp_iris"
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/components/esp_mosaico_app_recovery"
    "${CMAKE_CURRENT_LIST_DIR}/components/mosaico_camera_service"
    "${CMAKE_CURRENT_LIST_DIR}/components/mosaico_trial"
    "${CMAKE_CURRENT_LIST_DIR}/components/mosaico_integration")
idf_build_set_property(BOOTLOADER_EXTRA_COMPONENT_DIRS
    "${MOSAICO_UTILS_ROOT}/mosaico-tools/bootloader_components" APPEND)
set(MOSAICO_IRIS_PYTHON "${CMAKE_CURRENT_LIST_DIR}/.deps/host-env/bin/python")

# The BSP provides the LittleFS runtime and the board tools provide the image builder.
function(mosaico_create_system_image source_dir)
    partition_table_get_partition_info(system_size "--partition-name system" "size")
    if(NOT system_size)
        message(FATAL_ERROR "The ESP-Mosaico partition table must define system")
    endif()
    set(image "${CMAKE_BINARY_DIR}/system.bin")
    add_custom_target(littlefs_system_bin ALL
        COMMAND "${MOSAICO_IRIS_PYTHON}" -m littlefs create "${source_dir}" "${image}"
            "--fs-size=${system_size}" "--name-max=${CONFIG_LITTLEFS_OBJ_NAME_LEN}" --block-size=4096
        BYPRODUCTS "${image}" VERBATIM)
    esp_partition_register_target(system "${image}" DEPENDS littlefs_system_bin FLASH_IN_PROJECT)
endfunction()
