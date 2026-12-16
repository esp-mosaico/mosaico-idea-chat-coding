if(NOT CONFIG_MOSAICO_NAND_STORAGE_ENABLE OR CONFIG_LITTLEFS_CACHE_SIZE LESS 2048)
    message(FATAL_ERROR "ESP-Mosaico requires NAND storage and at least a 2048-byte LittleFS cache")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/idf_source.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/lwip_tcp_psram.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/newlib_file_pool.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cpu1_stacks.cmake")

# Extend only the S31 reset tail. Normal Iris ownership checks stay unchanged.
if(CONFIG_ESP_IRIS_ENABLE AND CONFIG_SPIRAM_XIP_FROM_PSRAM AND CONFIG_ESP_PANIC_HANDLER_IRAM)
    idf_component_get_property(iris_lib esp_iris COMPONENT_LIB)
    idf_component_get_property(iris_dir esp_iris COMPONENT_DIR)
    set_property(SOURCE "${iris_dir}/src/esp_iris_restart_s31.c" TARGET_DIRECTORY ${iris_lib}
        APPEND PROPERTY COMPILE_DEFINITIONS "iris_services_restart_claimed=mosaico_use_digital_reset")
endif()

# Both idle hooks traverse the task watchdog list under the TWDT spinlock.
# With SPIRAM_MALLOC_ALWAYSINTERNAL=0 even these small control objects can use PSRAM.
if(CONFIG_ESP_TASK_WDT_EN)
    mosaico_replace_idf_source(esp_system task_wdt/task_wdt.c
        "calloc(1, sizeof(twdt_entry_t))"
        "heap_caps_calloc(1, sizeof(twdt_entry_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)"
        "calloc(1, sizeof(twdt_obj_t))"
        "heap_caps_calloc(1, sizeof(twdt_obj_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)")
endif()

# Backport ESP-IDF 83b6b87669e4 (clear stale I2C interrupts before a transaction).
# A completion interrupt left by an earlier NACK can run the RX ISR during a probe.
mosaico_replace_idf_source(esp_driver_i2c i2c_master.c
    [=[    i2c_ll_rxfifo_rst(hal->dev);
    i2c_ll_enable_intr_mask(hal->dev, I2C_LL_MASTER_EVENT_INTR);
    portEXIT_CRITICAL(&i2c_master->base->spinlock);]=]
    [=[    i2c_ll_rxfifo_rst(hal->dev);
    i2c_master->contains_read = false;
    i2c_ll_clear_intr_mask(hal->dev, I2C_LL_INTR_MASK);
    i2c_ll_enable_intr_mask(hal->dev, I2C_LL_MASTER_EVENT_INTR);
    portEXIT_CRITICAL(&i2c_master->base->spinlock);]=]
    [=[    i2c_ll_master_set_fractional_divider(hal->dev, 0, 0);
    i2c_ll_enable_intr_mask(hal->dev, I2C_LL_MASTER_EVENT_INTR);]=]
    [=[    i2c_ll_master_set_fractional_divider(hal->dev, 0, 0);
    bus_handle->contains_read = false;
    i2c_ll_clear_intr_mask(hal->dev, I2C_LL_INTR_MASK);
    i2c_ll_enable_intr_mask(hal->dev, I2C_LL_MASTER_EVENT_INTR);]=])
# The generated source still includes i2c_private.h from the original directory.
idf_component_get_property(i2c_driver_lib esp_driver_i2c COMPONENT_LIB)
idf_component_get_property(i2c_driver_dir esp_driver_i2c COMPONENT_DIR)
target_include_directories(${i2c_driver_lib} PRIVATE "${i2c_driver_dir}")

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

# Build an Iris bundle with the app and its read-only SYSTEM image.
function(mosaico_add_bundle target output)
    add_custom_target(${target}
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/${target}"
        COMMAND "${MOSAICO_IRIS_PYTHON}" "${MOSAICO_UTILS_ROOT}/mosaico-tools/tools/prepare_system_update.py"
            --partition-csv "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/partitions.csv"
            --partition-table "${CMAKE_BINARY_DIR}/partition_table/partition-table.bin"
            --application "${CMAKE_BINARY_DIR}/${PROJECT_NAME}.bin"
            --data "system=${CMAKE_BINARY_DIR}/system.bin"
            --stage-dir "${CMAKE_BINARY_DIR}/${target}" --release "${PROJECT_VER}"
        COMMAND "${MOSAICO_IRIS_PYTHON}" "${MOSAICO_UTILS_ROOT}/ESP-Iris/components/esp_iris/tools/esp_iris.py"
            bundle build "${CMAKE_BINARY_DIR}/${target}/manifest.json"
            --component-root "${CMAKE_BINARY_DIR}/${target}" --output "${CMAKE_BINARY_DIR}/${output}"
        DEPENDS app partition_table_bin littlefs_system_bin
        BYPRODUCTS "${CMAKE_BINARY_DIR}/${output}" VERBATIM)
endfunction()

# The firmware provisions its DATA directory and seeds missing files at boot.
mosaico_add_bundle(system-update-bundle "${PROJECT_NAME}-system-update.irisfw")
mosaico_add_bundle(mosaico-install-bundle "${PROJECT_NAME}-install.irisfw")
