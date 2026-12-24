// SPDX-License-Identifier: Apache-2.0
#include "sdkconfig.h"
#if CONFIG_APP_MCP_SERVER
#include "app_mcp.h"
#include "app_mcp_revision.h"
#ifdef CONFIG_ESP_BOARD_ESP_MOSAICO
#include "bsp/esp_mosaico.h"
#include "bsp/display.h"

#define REPO_PATH "esp-mosaico/mosaico-idea-chat-coding"
#define REPO_URL "https://github.com/" REPO_PATH
#define RAW_URL "https://raw.githubusercontent.com/" REPO_PATH
#define BOARD_ROOT "application/edge_agent/boards/espressif/esp_mosaico"
// The component README is also available on older mirror revisions.
#define GUIDE "components/lua_modules/lua_module_mcp_server/README.md"
#define APP_SPEC "components/lua_modules/lua_module_app/skills/app_creator/references/app-package-spec.md"
#define EXPANSION_GUIDE BOARD_ROOT "/components/lua_module_mosaico_modules/skills/mosaico_expansion/references/modules.md"
#define CLOUD_FILE(path) REPO_URL "/blob/" MCP_CLOUD_REF "/" path

static bool add_mosaico(cJSON *board, cJSON *dev)
{
    bsp_board_variant_t variant;
    const char *revision = "unknown";
    if (bsp_board_variant_get(&variant) == ESP_OK) {
        if (variant == BSP_BOARD_VARIANT_V1_0) {
            revision = "v1.0";
        } else if (variant == BSP_BOARD_VARIANT_V1_2) {
            revision = "v1.2";
        }
    }
    cJSON *display = cJSON_AddObjectToObject(board, "display");
    bool pinned = MCP_CLOUD_COMMIT[0] != '\0';
    return display && cJSON_AddStringToObject(board, "hardware_revision", revision) &&
           cJSON_AddNumberToObject(display, "width", BSP_LCD_H_RES) &&
           cJSON_AddNumberToObject(display, "height", BSP_LCD_V_RES) &&
           cJSON_AddStringToObject(display, "panel", "CO5300") &&
           cJSON_AddStringToObject(dev, "repository", REPO_URL) &&
           cJSON_AddStringToObject(dev, "revision", MCP_CLOUD_REF) &&
           cJSON_AddBoolToObject(dev, "pinned", pinned) &&
           cJSON_AddStringToObject(dev, "guide", GUIDE) &&
           cJSON_AddStringToObject(dev, "guide_url", CLOUD_FILE(GUIDE)) &&
           cJSON_AddStringToObject(dev, "raw_url", RAW_URL "/" MCP_CLOUD_REF "/" GUIDE) &&
           cJSON_AddStringToObject(dev, "hardware_url", CLOUD_FILE(BOARD_ROOT "/README.md")) &&
           cJSON_AddStringToObject(dev, "expansion_url", CLOUD_FILE(EXPANSION_GUIDE)) &&
           cJSON_AddStringToObject(dev, "app_spec_url", CLOUD_FILE(APP_SPEC)) &&
           cJSON_AddStringToObject(dev, "fallback_url", REPO_URL "/tree/main") &&
           cJSON_AddStringToObject(dev, "board_root", BOARD_ROOT) &&
           cJSON_AddStringToObject(dev, "apps_root", BOARD_ROOT "/fatfs_image/apps");
}
#endif

bool app_mcp_describe(cJSON *value)
{
    cJSON *board = cJSON_AddObjectToObject(value, "board");
    cJSON *dev = cJSON_AddObjectToObject(value, "development");
    if (!board || !dev || !cJSON_AddStringToObject(board, "name", CONFIG_ESP_BOARD_NAME) ||
            !cJSON_AddStringToObject(board, "chip", CONFIG_IDF_TARGET) ||
            !cJSON_AddStringToObject(dev, "source_commit", MCP_SOURCE_COMMIT) ||
            !cJSON_AddStringToObject(dev, "source_state", MCP_SOURCE_STATE) ||
            !cJSON_AddStringToObject(dev, "lua_modules_root", "components/lua_modules")) {
        return false;
    }
#ifdef CONFIG_ESP_BOARD_ESP_MOSAICO
    return add_mosaico(board, dev);
#else
    return true;
#endif
}
#endif

#if CONFIG_APP_MCP_SERVER && CONFIG_ESP_BOARD_ESP_MOSAICO
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_jpeg_enc.h"
#include "mbedtls/base64.h"
#if CONFIG_APP_LUA_MODULE_DISPLAY
#include "lua_module_display.h"
#endif
#if CONFIG_APP_LUA_MODULE_LVGL
#include "lua_module_lvgl.h"
#endif

#define CAPTURE_ALIGNMENT 64
#define CAPTURE_JPEG_BYTES (128 * 1024)
#define CAPTURE_QUALITY 80

static esp_err_t encode_capture(uint16_t *pixels, char **output)
{
    jpeg_enc_config_t config = DEFAULT_JPEG_ENC_CONFIG();
    config.width = BSP_LCD_H_RES;
    config.height = BSP_LCD_V_RES;
    config.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.subsampling = JPEG_SUBSAMPLE_422;
    config.quality = CAPTURE_QUALITY;
    uint8_t *jpeg = heap_caps_aligned_alloc(CAPTURE_ALIGNMENT, CAPTURE_JPEG_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!jpeg) {
        return ESP_ERR_NO_MEM;
    }
    jpeg_enc_handle_t encoder = NULL;
    int bytes = 0;
    esp_err_t err = ESP_FAIL;
    if (jpeg_enc_open(&config, &encoder) == JPEG_ERR_OK) {
        jpeg_error_t status = jpeg_enc_process(encoder, (uint8_t *)pixels, BSP_LCD_H_RES * BSP_LCD_V_RES * sizeof(*pixels),
                                               jpeg, CAPTURE_JPEG_BYTES, &bytes);
        jpeg_enc_close(encoder);
        if (status == JPEG_ERR_OK && bytes > 0 && bytes <= CAPTURE_JPEG_BYTES) {
            size_t capacity = ((bytes + 2) / 3) * 4 + 1, written = 0;
            char *data = malloc(capacity);
            if (!data) {
                err = ESP_ERR_NO_MEM;
            } else if (mbedtls_base64_encode((unsigned char *)data, capacity, &written, jpeg, bytes) != 0) {
                free(data);
            } else {
                data[written] = 0;
                *output = data;
                err = ESP_OK;
            }
        }
    }
    free(jpeg);
    return err;
}

esp_err_t app_mcp_screenshot(claw_lua_runtime_handle_t runtime, const char *job_id, char **jpeg_base64)
{
    const size_t bytes = BSP_LCD_H_RES * BSP_LCD_V_RES * sizeof(uint16_t);
    uint16_t *pixels = heap_caps_aligned_alloc(CAPTURE_ALIGNMENT, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pixels) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
#if CONFIG_APP_LUA_MODULE_DISPLAY
    err = lua_module_display_capture(runtime, job_id, pixels, BSP_LCD_H_RES, BSP_LCD_V_RES);
#endif
#if CONFIG_APP_LUA_MODULE_LVGL
    if (err != ESP_OK) {
        err = lua_module_lvgl_capture(runtime, job_id, pixels, BSP_LCD_H_RES, BSP_LCD_V_RES);
    }
#endif
    if (err == ESP_OK) {
        err = encode_capture(pixels, jpeg_base64);
    }
    free(pixels);
    return err;
}
#endif
