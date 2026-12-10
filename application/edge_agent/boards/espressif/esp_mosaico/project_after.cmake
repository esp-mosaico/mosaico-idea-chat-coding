set(MOSAICO_IRIS_PYTHON "${CMAKE_CURRENT_LIST_DIR}/.deps/host-env/bin/python")

include("${CMAKE_CURRENT_LIST_DIR}/idf_source.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/lwip_tcp_psram.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/newlib_file_pool.cmake")

# The player exposes per-pipeline affinity but starts its command task internally.
if(CONFIG_ESP_PLAYER_ENABLE_AUDIO)
    mosaico_replace_idf_source(espressif__esp_player src/core/esp_player.c
        [=[#include "esp_player.h"]=] [=[#include "sdkconfig.h"
#include "esp_player.h"]=]
        [=[4096, 5, true, tskNO_AFFINITY)]=] [=[4096, 5, true, CONFIG_ESP_AUDIO_RENDER_MIXER_THREAD_CORE_ID)]=])
endif()

# The SPI completion ISR dereferences the descriptors embedded in the panel IO object.
mosaico_replace_idf_source(esp_lcd spi/esp_lcd_panel_io_spi.c
    [=[#include "esp_memory_utils.h"]=] [=[#include "esp_memory_utils.h"
#include "esp_heap_caps.h"]=]
    [=[spi_panel_io = calloc(1, sizeof(esp_lcd_panel_io_spi_t) + sizeof(lcd_spi_trans_descriptor_t) * io_config->trans_queue_depth);]=]
    [=[spi_panel_io = heap_caps_calloc(1, sizeof(esp_lcd_panel_io_spi_t) + sizeof(lcd_spi_trans_descriptor_t) * io_config->trans_queue_depth, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);]=])

# Board Manager 0.7.6 emits `i < 0` loops for revisions that remove no resources.
idf_component_get_property(gen_bmgr_lib gen_bmgr_codes COMPONENT_LIB)
set_source_files_properties("${CMAKE_SOURCE_DIR}/components/gen_bmgr_codes/gen_board_revision_v1_0.c"
    TARGET_DIRECTORY ${gen_bmgr_lib} PROPERTIES COMPILE_OPTIONS "-Wno-type-limits")

# Build an Iris System Update bundle from the app and SYSTEM, plus optional extra data images.
function(mosaico_add_bundle target output)
    add_custom_target(${target}
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/${target}"
        COMMAND "${MOSAICO_IRIS_PYTHON}" "${MOSAICO_UTILS_ROOT}/mosaico-tools/tools/prepare_system_update.py"
            --partition-csv "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/partitions.csv"
            --partition-table "${CMAKE_BINARY_DIR}/partition_table/partition-table.bin"
            --application "${CMAKE_BINARY_DIR}/${PROJECT_NAME}.bin"
            --data "system=${CMAKE_BINARY_DIR}/system.bin" ${ARGN}
            --stage-dir "${CMAKE_BINARY_DIR}/${target}" --release "${PROJECT_VER}"
        COMMAND "${MOSAICO_IRIS_PYTHON}" "${MOSAICO_UTILS_ROOT}/ESP-Iris/components/esp_iris/tools/esp_iris.py"
            bundle build "${CMAKE_BINARY_DIR}/${target}/manifest.json"
            --component-root "${CMAKE_BINARY_DIR}/${target}" --output "${CMAKE_BINARY_DIR}/${output}"
        DEPENDS app partition_table_bin fatfs_system_bin fatfs_storage_bin
        BYPRODUCTS "${CMAKE_BINARY_DIR}/${output}" VERBATIM)
endfunction()

# The routine bundle preserves DATA on the same layout. The install bundle writes the DATA seed.
mosaico_add_bundle(system-update-bundle "${PROJECT_NAME}-system-update.irisfw")
mosaico_add_bundle(mosaico-install-bundle "${PROJECT_NAME}-install.irisfw"
    --data "storage=${CMAKE_BINARY_DIR}/storage.bin")
