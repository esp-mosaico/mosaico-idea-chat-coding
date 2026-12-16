/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "audio_hub.h"
#include "bsp/esp_mosaico.h"
#include "claw_paths.h"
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
#include "mosaico_camera_service.h"
#include "sdkconfig.h"

#if CONFIG_MOSAICO_NAND_STORAGE_ENABLE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include "mosaico_nand_storage.h"

#define MOSAICO_NAND_MOUNT_PATH        "/nand"
#define MOSAICO_NAND_DATA_PATH         MOSAICO_NAND_MOUNT_PATH "/claw"
#define MOSAICO_NAND_LEGACY_RESET_PATH MOSAICO_NAND_MOUNT_PATH "/.claw-reset"
#define MOSAICO_NAND_TRASH_PATH        MOSAICO_NAND_MOUNT_PATH "/.claw-trash"
#define MOSAICO_NAND_RESET_TEMPLATE    MOSAICO_NAND_TRASH_PATH "/reset-XXXXXX"
#endif

/* Board Manager peripheral that owns mainboard I2C0. */
#define MAINBOARD_I2C_NAME "i2c_master"

static const char *TAG = "mosaico_integration";

/* The Board Manager device handles point here so they stay non-NULL even when unavailable. */
static mosaico_camera_service_handle_t s_camera_service;
static claw_board_storage_handle_t s_nand_storage;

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

#if CONFIG_MOSAICO_NAND_STORAGE_ENABLE
/* Walk a private LittleFS tree iteratively using one open DIR and a growable path. */
static int remove_reset_tree(const char *root)
{
    const size_t root_len = strlen(root);
    size_t capacity = root_len + 1;
    char *path = strdup(root);
    if (!path) {
        return ENOMEM;
    }
    int error = 0;
    while (error == 0) {
        DIR *dir = opendir(path);
        if (!dir) {
            error = errno;
            if (error == ENOTDIR) {
                error = unlink(path) == 0 ? 0 : errno;
            } else if (error == ENOENT) {
                error = 0;
            }
        } else {
            struct dirent *entry;
            do {
                errno = 0;
                entry = readdir(dir);
            } while (entry && (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0));
            bool descend = entry != NULL;
            if (descend) {
                size_t parent_len = strlen(path);
                size_t name_len = strlen(entry->d_name);
                size_t needed = parent_len + name_len + 2;
                if (needed > capacity) {
                    char *grown = realloc(path, needed);
                    if (grown) {
                        path = grown;
                        capacity = needed;
                    } else {
                        error = ENOMEM;
                    }
                }
                if (error == 0) {
                    path[parent_len] = '/';
                    memcpy(path + parent_len + 1, entry->d_name, name_len + 1);
                }
            } else {
                error = errno;
            }
            if (closedir(dir) != 0 && error == 0) {
                error = errno;
            }
            if (descend) {
                continue;
            }
            if (error == 0 && rmdir(path) != 0) {
                error = errno;
            }
        }
        if (strlen(path) == root_len) {
            break;
        }
        *strrchr(path, '/') = '\0';
    }
    free(path);
    path = NULL;
    return error;
}

static void cleanup_reset_tree(const char *path)
{
    int error = remove_reset_tree(path);
    if (error != 0) {
        ESP_LOGW(TAG, "DATA reset cleanup of %s will retry at boot: %s", path, strerror(error));
    }
}

static esp_err_t move_nand_data_aside(char *reset_dir)
{
    struct stat st;
    if (stat(MOSAICO_NAND_DATA_PATH, &st) != 0) {
        ESP_RETURN_ON_FALSE(errno == ENOENT, ESP_FAIL, TAG, "Failed to check DATA: %s", strerror(errno));
        reset_dir[0] = '\0';
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(mkdir(MOSAICO_NAND_TRASH_PATH, 0700) == 0 || errno == EEXIST,
                        ESP_FAIL, TAG, "Failed to create DATA reset directory: %s", strerror(errno));
    ESP_RETURN_ON_FALSE(mkdtemp(reset_dir), ESP_FAIL, TAG, "Failed to reserve DATA reset directory: %s", strerror(errno));
    const char suffix[] = "/data";
    char reset_data[sizeof(MOSAICO_NAND_RESET_TEMPLATE) + sizeof(suffix) - 1];
    snprintf(reset_data, sizeof(reset_data), "%s%s", reset_dir, suffix);
    ESP_RETURN_ON_FALSE(rename(MOSAICO_NAND_DATA_PATH, reset_data) == 0,
                        ESP_FAIL, TAG, "Failed to move DATA for reset: %s", strerror(errno));
    return ESP_OK;
}

static esp_err_t ensure_nand_data_dir(void)
{
    if (mkdir(MOSAICO_NAND_DATA_PATH, 0777) != 0) {
        struct stat st;
        ESP_RETURN_ON_FALSE(errno == EEXIST && stat(MOSAICO_NAND_DATA_PATH, &st) == 0 && S_ISDIR(st.st_mode),
                            ESP_FAIL, TAG, "Open NAND DATA directory %s failed", MOSAICO_NAND_DATA_PATH);
    }
    return ESP_OK;
}

static esp_err_t nand_storage_reset(void *ctx)
{
    (void)ctx;
    char reset_dir[] = MOSAICO_NAND_RESET_TEMPLATE;
    ESP_RETURN_ON_ERROR(move_nand_data_aside(reset_dir), TAG, "Reset NAND DATA failed");
    if (reset_dir[0] != '\0') {
        cleanup_reset_tree(reset_dir);
    }
    return ensure_nand_data_dir();
}

static esp_err_t nand_storage_space(void *ctx, uint64_t *total_bytes, uint64_t *free_bytes)
{
    (void)ctx;
    ESP_RETURN_ON_FALSE(total_bytes != NULL && free_bytes != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Space output is NULL");
    uint64_t total = 0;
    uint64_t used = 0;
    ESP_RETURN_ON_ERROR(mosaico_nand_storage_info(&total, &used), TAG, "Query NAND capacity failed");
    *total_bytes = total;
    *free_bytes = total >= used ? total - used : 0;
    return ESP_OK;
}
#endif

/* NAND mount failures are logged and leave mount_point NULL so app_fs can fall back to SD/flash. */
static int nand_storage_init(void *config, int cfg_size, void **device_handle)
{
    (void)config;
    (void)cfg_size;
    memset(&s_nand_storage, 0, sizeof(s_nand_storage));
    *device_handle = &s_nand_storage;
#if CONFIG_MOSAICO_NAND_STORAGE_ENABLE
    mosaico_nand_storage_config_t nand_cfg = MOSAICO_NAND_STORAGE_DEFAULT_CONFIG();
    nand_cfg.base_path = MOSAICO_NAND_MOUNT_PATH;
    esp_err_t err = mosaico_nand_storage_mount(&nand_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Mount NAND LittleFS failed: %s", esp_err_to_name(err));
        return ESP_OK;
    }
    /* The NAND volume may be shared with Vibe Mode; only clear Claw's private subtrees. */
    cleanup_reset_tree(MOSAICO_NAND_LEGACY_RESET_PATH);
    cleanup_reset_tree(MOSAICO_NAND_TRASH_PATH);
    err = ensure_nand_data_dir();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Prepare NAND DATA directory failed: %s", esp_err_to_name(err));
        (void)mosaico_nand_storage_unmount();
        return ESP_OK;
    }
    s_nand_storage = (claw_board_storage_handle_t) {
        .mount_point = MOSAICO_NAND_DATA_PATH,
        .get_space = nand_storage_space,
        .reset = nand_storage_reset,
        .ctx = NULL,
    };
#endif
    return ESP_OK;
}

static int nand_storage_deinit(void *device_handle)
{
    claw_board_storage_handle_t *storage = device_handle;
    if (!storage) {
        return ESP_OK;
    }
#if CONFIG_MOSAICO_NAND_STORAGE_ENABLE
    if (storage->mount_point != NULL) {
        esp_err_t err = mosaico_nand_storage_unmount();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Unmount NAND storage failed: %s", esp_err_to_name(err));
            return err;
        }
    }
#endif
    memset(storage, 0, sizeof(*storage));
    return ESP_OK;
}

CUSTOM_DEVICE_IMPLEMENT(fs_board_storage, nand_storage_init, nand_storage_deinit);
