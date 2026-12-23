/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sdkconfig.h"

#if CONFIG_APP_SYSTEM_UI_ENABLE && CONFIG_CLAW_IM_WECHAT
#include "app_wechat.h"

#define WECHAT_APP_ID "wechat"

static bool authorize(void *apps, const char *job)
{
    return claw_app_service_is_builtin_launcher_job(apps, job, WECHAT_APP_ID);
}

// Protect against a web configuration change between generating the code and local confirmation.
static esp_err_t read_revision(void *settings, uint32_t *revision)
{
    cJSON *root = NULL;
    esp_err_t err = app_config_get_json(settings, wechat_settings_schema.id, NULL, &root);
    if (err == ESP_OK) {
        const cJSON *meta = cJSON_GetObjectItemCaseSensitive(root, "_meta");
        const cJSON *providers = cJSON_GetObjectItemCaseSensitive(meta, "providers");
        const cJSON *item = cJSON_GetArrayItem(providers, 0);
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(item, "revision");
        if (cJSON_IsNumber(value) && !cJSON_HasObjectItem(meta, "pending_operation_id")) {
            *revision = (uint32_t)value->valuedouble;
        } else {
            err = ESP_ERR_INVALID_STATE;
        }
    }
    cJSON_Delete(root);
    return err;
}

static esp_err_t save_login(void *settings, const claw_im_wechat_qr_status_t *raw,
                            uint32_t revision, uint32_t *operation)
{
    cJSON *patch = cJSON_CreateObject();
    cJSON *revisions = patch ? cJSON_AddObjectToObject(patch, "_revisions") : NULL;
    esp_err_t err = ESP_ERR_NO_MEM;
    if (revisions && cJSON_AddNumberToObject(revisions, wechat_settings_schema.id, revision) &&
            cJSON_AddStringToObject(patch, "wechat_enabled", "true") &&
            cJSON_AddStringToObject(patch, "wechat_token", raw->token) &&
            cJSON_AddStringToObject(patch, "wechat_base_url", raw->base_url) &&
            cJSON_AddStringToObject(patch, "wechat_account_id", raw->account_id)) {
        err = app_config_submit(settings, patch, operation, NULL);
        if (err == ESP_OK) {
            return ESP_OK;
        }
    }
    cJSON_Delete(patch);
    return err;
}

lua_module_im_wechat_t app_wechat_bind(claw_im_host_handle_t host, claw_app_service_handle_t apps,
                                       app_config_handle_t settings)
{
    return (lua_module_im_wechat_t) {
        .host = host, .apps = apps, .settings = settings,
        .authorize = authorize, .revision = read_revision, .submit = save_login,
    };
}
#endif
