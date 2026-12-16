/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "audio_hub.h"
#include "bsp/esp_mosaico.h"
#include "esp_board_manager_includes.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_private/freertos_idf_additions_priv.h"
#include "esp_private/system_internal.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "periph_i2s.h"
#include "gen_board_revisions.h"
#include "iris_ota_support.h"
#include "mosaico_camera_service.h"

/* Board Manager peripheral that owns mainboard I2C0. */
#define MAINBOARD_I2C_NAME "i2c_master"

static const char *TAG = "mosaico_integration";

/* The Board Manager device handle points here so it stays non-NULL even when the service is unavailable. */
static mosaico_camera_service_handle_t s_camera_service;

#if CONFIG_MOSAICO_CPU1_PSRAM_STACKS
/* These drivers use vTaskDelete, including self-deletion. Use IDF's dynamic
 * stack allocator so the port still owns TCB and coprocessor cleanup. */
BaseType_t mosaico_create_pinned_task(TaskFunction_t entry, const char *name, uint32_t stack_bytes, void *arg,
                                      UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    if (core != 1) {
        return xTaskCreatePinnedToCore(entry, name, stack_bytes, arg, priority, task, core);
    }
    return prvTaskCreateDynamicPinnedToCoreWithCaps(entry, name, stack_bytes, arg, priority, core,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, task);
}
#endif

#if CONFIG_ESP_IRIS_ENABLE && CONFIG_SPIRAM_XIP_FROM_PSRAM && CONFIG_ESP_PANIC_HANDLER_IRAM
bool iris_services_restart_claimed(void);

/* A CPU-only reset after a panic can stall the next S31 XIP boot until the
 * LP watchdog resets the chip. The SDK has already recorded the reset hint.
 * Reuse Iris's digital self-reset after cache writeback and clock restore. */
bool IRAM_ATTR mosaico_use_digital_reset(void)
{
    const esp_reset_reason_t hint = esp_reset_reason_get_hint();
    return hint == ESP_RST_PANIC || hint == ESP_RST_INT_WDT || hint == ESP_RST_TASK_WDT ||
           iris_services_restart_claimed();
}
#endif

/* Overrides the weak hook in main.c; Iris owns the application USB link. */
void edge_agent_board_start(void)
{
    iris_ota_support_start();
}

void edge_agent_board_storage_failed(esp_err_t error)
{
    ESP_LOGE(TAG, "Claw storage unavailable: %s. Returning to Vibe Mode", esp_err_to_name(error));
    ESP_ERROR_CHECK_WITHOUT_ABORT(iris_ota_support_enter_recovery());
}

/* I2S installs its DMA interrupts on the core calling the driver. Board
 * Manager owns the configuration and handle until this synchronous call returns. */
typedef struct {
    void *config;
    int size;
    void **handle;
    SemaphoreHandle_t done;
    esp_err_t result;
} i2s_init_request_t;

#define I2S_INIT_STACK_BYTES 4096

static void init_i2s_task(void *arg)
{
    i2s_init_request_t *request = arg;
    request->result = periph_i2s_init(request->config, request->size, request->handle);
    xSemaphoreGive(request->done);
    vTaskDelete(NULL);
}

static esp_err_t init_audio_i2s(void *config, int size, void **handle)
{
    StaticSemaphore_t done_storage;
    i2s_init_request_t request = {
        .config = config,
        .size = size,
        .handle = handle,
        .done = xSemaphoreCreateBinaryStatic(&done_storage),
    };
    if (xTaskCreatePinnedToCore(init_i2s_task, "i2s_init", I2S_INIT_STACK_BYTES, &request,
                                uxTaskPriorityGet(NULL), NULL, AUDIO_HUB_TASK_CORE) != pdPASS) {
        vSemaphoreDelete(request.done);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(request.done, portMAX_DELAY);
    vSemaphoreDelete(request.done);
    return request.result;
}

/* The generated tables describe v1.1 / v1.2; v1.0 boards apply the v1_0 revision before any driver starts. */
esp_err_t esp_board_runtime_pre_init(void)
{
    ESP_RETURN_ON_ERROR(esp_board_periph_set_ops("i2s_audio_out", init_audio_i2s, periph_i2s_deinit), TAG, "set TX ops");
    ESP_RETURN_ON_ERROR(esp_board_periph_set_ops("i2s_audio_in", init_audio_i2s, periph_i2s_deinit), TAG, "set RX ops");
    bsp_board_variant_t variant = BSP_BOARD_VARIANT_V1_2;
    esp_err_t err = bsp_board_variant_get(&variant);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Hardware version unknown (%s); using the v1.1/v1.2 pin map", esp_err_to_name(err));
        return ESP_OK;
    }
    if (variant != BSP_BOARD_VARIANT_V1_0) {
        return ESP_OK;
    }
    err = gen_board_revision_apply_v1_0();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Apply v1.0 board revision failed: %s", esp_err_to_name(err));
    }
    return err;
}

/* v1.0 expansion slots sit on mainboard I2C0; without this the BSP would create a second I2C0 and detach the live pins. */
static esp_err_t share_mainboard_i2c(void)
{
    i2c_master_bus_handle_t bus = NULL;
    ESP_RETURN_ON_ERROR(esp_board_periph_get_handle(MAINBOARD_I2C_NAME, (void **)&bus), TAG, "get mainboard I2C failed");
    return bsp_i2c_attach(bus);
}

/* The camera is optional: failures are logged and never fail Board Manager init. */
static int camera_service_init(void *config, int cfg_size, void **device_handle)
{
    (void)config;
    (void)cfg_size;
    *device_handle = &s_camera_service;
    esp_err_t err = share_mainboard_i2c();
    if (err == ESP_OK) {
        err = mosaico_camera_service_create(&s_camera_service);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera service unavailable: %s", esp_err_to_name(err));
    }
    return ESP_OK;
}

static int camera_service_deinit(void *device_handle)
{
    mosaico_camera_service_handle_t *service = device_handle;
    if (*service == NULL) {
        return ESP_OK;
    }
    esp_err_t err = mosaico_camera_service_delete(*service);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Delete camera service failed: %s", esp_err_to_name(err));
        return err;
    }
    *service = NULL;
    return ESP_OK;
}

CUSTOM_DEVICE_IMPLEMENT(camera_service, camera_service_init, camera_service_deinit);
