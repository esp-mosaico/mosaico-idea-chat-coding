/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sdkconfig.h"

#if CONFIG_APP_SYSTEM_UI_ENABLE && CONFIG_CLAW_IM_WECHAT
#include <stdlib.h>
#include <string.h>
#include "app_runtime.h"
#include "app_wechat.h"
#include "esp_log.h"

static const char *TAG = "app_wechat";

static system_ui_wechat_phase_t channel_phase(claw_im_host_handle_t im)
{
    switch (claw_im_host_wechat_state(im)) {
    case CLAW_WECHAT_DISABLED:
        return SYSTEM_UI_WX_DISABLED;
    case CLAW_WECHAT_UNBOUND:
        return SYSTEM_UI_WX_UNBOUND;
    case CLAW_WECHAT_CONNECTING:
        return SYSTEM_UI_WX_CONNECTING;
    case CLAW_WECHAT_CONNECTED:
        return SYSTEM_UI_WX_CONNECTED;
    case CLAW_WECHAT_AUTH_FAILED:
        return SYSTEM_UI_WX_AUTH_FAILED;
    default:
        return SYSTEM_UI_WX_RETRYING;
    }
}

// Protect against a web configuration change between generating the code and local confirmation.
static esp_err_t read_revision(app_config_handle_t settings, uint32_t *revision)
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

static esp_err_t save_login(app_config_handle_t settings, const claw_im_wechat_qr_status_t *raw,
                            system_ui_wechat_view_t *view)
{
    if (view->phase != SYSTEM_UI_WX_CONFIRM || !raw->completed ||
            strcmp(view->account, raw->account_id) || !raw->token[0]) {
        return ESP_ERR_INVALID_STATE;
    }
    cJSON *patch = cJSON_CreateObject();
    cJSON *revisions = patch ? cJSON_AddObjectToObject(patch, "_revisions") : NULL;
    esp_err_t err = ESP_ERR_NO_MEM;
    if (revisions && cJSON_AddNumberToObject(revisions, wechat_settings_schema.id, view->revision) &&
            cJSON_AddStringToObject(patch, "wechat_enabled", "true") &&
            cJSON_AddStringToObject(patch, "wechat_token", raw->token) &&
            cJSON_AddStringToObject(patch, "wechat_base_url", raw->base_url) &&
            cJSON_AddStringToObject(patch, "wechat_account_id", raw->account_id)) {
        uint32_t operation = 0;
        err = app_config_submit(settings, patch, &operation, NULL);
        if (err == ESP_OK) {
            view->operation = operation;
            return ESP_OK;
        }
    }
    cJSON_Delete(patch);
    return err;
}

static void read_login(claw_im_wechat_qr_handle_t qr, app_config_handle_t settings, bool save,
                       system_ui_wechat_view_t *view)
{
    claw_im_wechat_qr_status_t *raw = calloc(1, sizeof(*raw));
    esp_err_t err = raw ? claw_im_wechat_qr_device_read(qr, raw) : ESP_ERR_NO_MEM;
    if (save) {
        if (err == ESP_OK) {
            err = save_login(settings, raw, view);
        }
        view->phase = err == ESP_OK ? SYSTEM_UI_WX_SAVING : SYSTEM_UI_WX_SAVE_FAILED;
    } else if (err != ESP_OK || (!raw->active && !raw->completed)) {
        view->phase = SYSTEM_UI_WX_FAILED;
    } else if (raw->completed) {
        strlcpy(view->account, raw->account_id, sizeof(view->account));
        view->phase = SYSTEM_UI_WX_CONFIRM;
    } else if (!strcmp(raw->status, "scanned") || !strcmp(raw->status, "redirected")) {
        view->phase = SYSTEM_UI_WX_SCANNED;
    } else if (raw->qr_data_url[0]) {
        strlcpy(view->qr, raw->qr_data_url, sizeof(view->qr));
        view->phase = SYSTEM_UI_WX_SCAN;
    } else {
        view->phase = SYSTEM_UI_WX_STARTING;
    }
    if (raw) {
        volatile char *secret = raw->token;
        for (size_t i = 0; i < sizeof(raw->token); ++i) {
            secret[i] = 0;
        }
        free(raw);
    }
}

static void update_view(claw_im_host_handle_t im, app_config_handle_t settings, system_ui_wechat_action_t action,
                        system_ui_wechat_view_t *view)
{
    claw_im_wechat_qr_handle_t qr = claw_im_host_get_wechat_qr(im);
    if (action == SYSTEM_UI_WECHAT_CANCEL) {
        if (claw_im_wechat_qr_device_cancel(qr) != ESP_OK) {
            ESP_LOGW(TAG, "Could not release device login");
        }
        return;
    }
    if (view->operation) {
        if (view->login) {
            view->login = claw_im_wechat_qr_device_cancel(qr) != ESP_OK;
        }
        bool done = false;
        esp_err_t result = ESP_OK;
        esp_err_t err = app_config_operation_result(settings, view->operation, &done, &result);
        if (err == ESP_OK && !done) {
            return;
        }
        view->operation = 0;
        view->phase = err == ESP_OK && result == ESP_OK ? channel_phase(im) : SYSTEM_UI_WX_SAVE_FAILED;
        return;
    }
    if (action == SYSTEM_UI_WECHAT_START) {
        view->qr[0] = 0;
        view->account[0] = 0;
        esp_err_t err = read_revision(settings, &view->revision);
        if (err == ESP_OK) {
            err = claw_im_wechat_qr_device_start(qr);
        }
        if (err != ESP_OK) {
            view->phase = err == ESP_ERR_INVALID_STATE ? SYSTEM_UI_WX_BUSY : SYSTEM_UI_WX_FAILED;
            return;
        }
        view->login = true;
    }
    if (view->login) {
        // The completed session is immutable until this controller saves or replaces it.
        if (action == SYSTEM_UI_WECHAT_READ && view->phase == SYSTEM_UI_WX_CONFIRM) {
            return;
        }
        read_login(qr, settings, action == SYSTEM_UI_WECHAT_SAVE, view);
        if (view->phase == SYSTEM_UI_WX_FAILED || action == SYSTEM_UI_WECHAT_SAVE) {
            view->login = claw_im_wechat_qr_device_cancel(qr) != ESP_OK;
        }
    } else if (view->phase != SYSTEM_UI_WX_SAVE_FAILED && view->phase != SYSTEM_UI_WX_FAILED &&
               view->phase != SYSTEM_UI_WX_BUSY) {
        view->phase = channel_phase(im);
    }
}

void app_wechat_update(void *ctx, system_ui_wechat_action_t action, system_ui_wechat_view_t *view)
{
    app_config_handle_t settings = NULL;
    claw_im_host_handle_t im = app_runtime_acquire_im(ctx, &settings);
    if (im) {
        update_view(im, settings, action, view);
        app_runtime_release(ctx);
    } else if (view) {
        view->phase = SYSTEM_UI_WX_LOADING;
    }
}
#endif
