if(NOT CONFIG_MOSAICO_CPU1_PSRAM_STACKS)
    return()
endif()

# The static idle allocation callback has no core argument. Select the stack
# while the kernel still has the core index, without relying on creation order.
set(idle_alloc "vApplicationGetIdleTaskMemory( &pxIdleTaskTCBBuffer, &pxIdleTaskStackBuffer, &ulIdleTaskStackSize );")
set(cpu1_idle [=[if( xCoreID == 1 )
            {
                xReturn = xTaskCreatePinnedToCoreWithCaps( prvIdleTask, cIdleName, configMINIMAL_STACK_SIZE,
                                                          NULL, portPRIVILEGE_BIT, &xIdleTaskHandle[ xCoreID ],
                                                          xCoreID, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT );
                continue;
            }]=])
mosaico_replace_idf_source(freertos FreeRTOS-Kernel/tasks.c
    "${idle_alloc}" "${cpu1_idle}\n            ${idle_alloc}")

# Restrict the allocator to the translation units that own these four workers.
# Xiaozhi selects its stack explicitly through APP_XIAOZHI_STACK_PSRAM.
function(mosaico_cpu1_stack component source)
    idf_component_get_property(lib ${component} COMPONENT_LIB)
    idf_component_get_property(dir ${component} COMPONENT_DIR)
    set_property(SOURCE "${dir}/${source}" TARGET_DIRECTORY ${lib}
        APPEND PROPERTY COMPILE_DEFINITIONS "xTaskCreatePinnedToCore=mosaico_create_pinned_task")
endfunction()

mosaico_cpu1_stack(esp_system esp_ipc.c)
idf_build_get_property(mosaico_components BUILD_COMPONENTS)
if(espressif__esp_tinyusb IN_LIST mosaico_components)
    mosaico_cpu1_stack(espressif__esp_tinyusb tinyusb_task.c)
endif()
mosaico_cpu1_stack(audio_hub src/audio_capture.c)
mosaico_cpu1_stack(audio_hub src/audio_mixer.c)
