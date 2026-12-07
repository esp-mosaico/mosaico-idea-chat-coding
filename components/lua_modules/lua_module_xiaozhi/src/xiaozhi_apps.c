/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <string.h>

#define XZ_APP_PAGE_SIZE 8

typedef struct {
    cJSON *apps;
    uint32_t seen, offset;
} app_page_t;

static esp_err_t append_app(const app_registry_entry_t *entry, void *ctx)
{
    app_page_t *page = ctx;
    uint32_t index = page->seen++;
    if (index < page->offset || index - page->offset >= XZ_APP_PAGE_SIZE) {
        return ESP_OK;
    }
    cJSON *item = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(page->apps, item)) {
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    return cJSON_AddStringToObject(item, "app_id", entry->app_id) &&
           cJSON_AddStringToObject(item, "display_name", entry->display_name) ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t list_apps(claw_xiaozhi_handle_t s, uint32_t offset, cJSON *body)
{
    app_page_t page = {.offset = offset, .apps = cJSON_AddArrayToObject(body, "apps")};
    esp_err_t err = page.apps ? claw_app_service_foreach_desktop(s->apps, append_app, &page) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        uint32_t returned = (uint32_t)cJSON_GetArraySize(page.apps);
        bool more = page.seen > offset && page.seen - offset > returned;
        if (!(more ? cJSON_AddNumberToObject(body, "next_cursor", offset + returned) : cJSON_AddNullToObject(body, "next_cursor"))) {
            err = ESP_ERR_NO_MEM;
        }
    }
    return err;
}

esp_err_t xz_desktop_command(claw_xiaozhi_handle_t s, const char *session, const cJSON *id, const cJSON *args,
                             const claw_execution_context_t *ctx, xz_app_receipt_t *last, cJSON **out)
{
    *out = NULL;
    const char *action = xz_string(args, "action"), *app = xz_string(args, "app_id");
    const cJSON *cursor = cJSON_GetObjectItemCaseSensitive(args, "cursor");
    uint32_t offset = 0;
    int fields = cJSON_GetArraySize(args);
    bool list = action && !strcmp(action, "list") && fields == 1 + (cursor != NULL) && (!cursor || xz_uint(cursor, 0, &offset));
    bool open = action && !strcmp(action, "open") && app_registry_id_is_valid(app) && fields == 2;
    bool replay = last->rpc_id && !strcmp(session, last->session) && xz_same_id(id, last->rpc_id);
    if ((!list && !open) || (replay && (!open || strcmp(app, last->app_id)))) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *body = cJSON_CreateObject();
    if (!body) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    if (list) {
        err = list_apps(s, offset, body);
    } else {
        if (!replay) {
            cJSON *saved_id = cJSON_Duplicate(id, true);
            claw_lua_job_id_t job;
            bool running;
            err = saved_id ? claw_app_service_open_desktop(s->apps, app, ctx, job, &running) : ESP_ERR_NO_MEM;
            if (err == ESP_OK) {
                // Keep the admission even if allocating or delivering the MCP reply fails.
                cJSON_Delete(last->rpc_id);
                last->rpc_id = saved_id;
                strlcpy(last->session, session, sizeof(last->session));
                strlcpy(last->app_id, app, sizeof(last->app_id));
                memcpy(last->job, job, sizeof(job));
                last->already_running = running;
                xSemaphoreTake(s->mutex, portMAX_DELAY);
                strlcpy(s->status.last_opened_app, app, sizeof(s->status.last_opened_app));
                xSemaphoreGive(s->mutex);
                if (s->on_app_open) {
                    s->on_app_open(s->app_open_ctx, (uint32_t)ctx->session_id);
                }
            } else {
                cJSON_Delete(saved_id);
            }
        }
        if (err == ESP_OK && (!cJSON_AddStringToObject(body, "status", last->already_running ? "already_running" : "started") ||
                              !cJSON_AddStringToObject(body, "app_id", last->app_id) || !cJSON_AddStringToObject(body, "job_id", last->job))) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err == ESP_OK) {
        *out = body;
    } else {
        cJSON_Delete(body);
    }
    return err;
}
