/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "app_voice_internal.h"
#include <math.h>
#include <stdlib.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#define APP_PAGE_SIZE 8
// Hidden Apps need not fit the Launcher's title limit. Bound the combined
// encoded titles on a page while always allowing the next entry to advance.
#define APP_PAGE_TITLE_BYTES 4096

typedef struct {
    cJSON *apps;
    uint32_t seen, offset;
    size_t title_bytes;
    bool full;
} app_page_t;

// Use only voice-facing metadata, never package paths, default arguments or ACLs.
static bool app_metadata(cJSON *item, const app_registry_entry_t *entry)
{
    return cJSON_AddStringToObject(item, "app_id", entry->app_id) &&
           cJSON_AddStringToObject(item, "display_name", entry->display_name) &&
           cJSON_AddStringToObject(item, "run_mode", entry->background ? "background" : "foreground") &&
           cJSON_AddBoolToObject(item, "visible", entry->visible);
}

static esp_err_t append_app(const app_registry_entry_t *entry, void *ctx)
{
    app_page_t *page = ctx;
    uint32_t index = page->seen++;
    if (index < page->offset || index - page->offset >= APP_PAGE_SIZE || page->full) {
        return ESP_OK;
    }
    size_t title_bytes = 0;
    for (const unsigned char *p = (const unsigned char *)entry->display_name; *p; ++p) {
        title_bytes += *p < ' ' ? 6 : (*p == '"' || *p == '\\') ? 2 : 1;
    }
    if (index > page->offset && page->title_bytes + title_bytes > APP_PAGE_TITLE_BYTES) {
        page->full = true;
        return ESP_OK;
    }
    page->title_bytes += title_bytes;
    cJSON *item = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(page->apps, item)) {
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    return app_metadata(item, entry) ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t list_apps(claw_app_service_handle_t service, uint32_t offset, cJSON *body)
{
    app_page_t page = {.offset = offset, .apps = cJSON_AddArrayToObject(body, "apps")};
    esp_err_t err = page.apps ? claw_app_service_foreach_voice(service, append_app, &page) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        uint32_t returned = (uint32_t)cJSON_GetArraySize(page.apps);
        bool more = page.seen > offset && page.seen - offset > returned;
        if (!(more ? cJSON_AddNumberToObject(body, "next_cursor", offset + returned) : cJSON_AddNullToObject(body, "next_cursor"))) {
            err = ESP_ERR_NO_MEM;
        }
    }
    return err;
}

#define APP_READY_WAIT_US (2LL * 1000000)
#define APP_READY_CHECK_MS 20

static const char *string(const cJSON *obj, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
}

static bool flag(const cJSON *obj, const char *key)
{
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(obj, key));
}

static bool valid_value(const cJSON *value, const char *type)
{
    if (!type) {
        return false;
    }
    if (cJSON_IsNumber(value) && isfinite(value->valuedouble)) {
        return !strcmp(type, "number") || (!strcmp(type, "integer") && trunc(value->valuedouble) == value->valuedouble);
    }
    return (cJSON_IsString(value) && !strcmp(type, "string")) || (cJSON_IsBool(value) && !strcmp(type, "boolean"));
}

esp_err_t app_voice_validate(const cJSON *commands, const app_voice_launch_t *launch, bool *auto_start)
{
    const cJSON *spec = cJSON_GetObjectItemCaseSensitive(commands, launch->command);
    if (!flag(spec, "allow_voice")) {
        return ESP_ERR_NOT_ALLOWED;
    }
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(spec, "parameters");
    const cJSON *param, *value;
    cJSON_ArrayForEach(param, params) {
        if (flag(param, "required") && !cJSON_GetObjectItemCaseSensitive(launch->payload, param->string)) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    cJSON_ArrayForEach(value, launch->payload) {
        param = cJSON_GetObjectItemCaseSensitive(params, value->string);
        if (cJSON_GetObjectItemCaseSensitive(launch->payload, value->string) != value ||
                !valid_value(value, string(param, "type"))) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    *auto_start = flag(spec, "auto_start");
    return ESP_OK;
}

typedef struct {
    const char *id;
    cJSON *description;
    bool found;
} voice_lookup_t;

static esp_err_t describe(const app_registry_entry_t *entry, void *ctx)
{
    voice_lookup_t *lookup = ctx;
    if (strcmp(entry->app_id, lookup->id)) {
        return ESP_OK;
    }
    lookup->found = true;
    cJSON *body = lookup->description;
    if (!body) {
        return ESP_OK;
    }
    cJSON *published = cJSON_AddObjectToObject(body, "commands");
    if (!published || !app_metadata(body, entry)) {
        return ESP_ERR_NO_MEM;
    }
    if (!entry->commands_json) {
        return ESP_OK;
    }
    cJSON *commands = cJSON_Parse(entry->commands_json);
    if (!commands) {
        return ESP_ERR_NO_MEM;
    }
    cJSON *cmd, *next;
    for (cmd = commands->child; cmd; cmd = next) {
        next = cmd->next;
        if (!flag(cmd, "allow_voice")) {
            continue;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(cmd, "apps");
        cJSON_DeleteItemFromObjectCaseSensitive(cmd, "rules");
        cJSON_DeleteItemFromObjectCaseSensitive(cmd, "allow_voice");
        cJSON *copy = cJSON_Duplicate(cmd, true);
        if (!copy || !cJSON_AddItemToObject(published, cmd->string, copy)) {
            cJSON_Delete(copy);
            cJSON_Delete(commands);
            return ESP_ERR_NO_MEM;
        }
    }
    cJSON_Delete(commands);
    return ESP_OK;
}

static esp_err_t status_reply(cJSON *body, const char *id, const char *job, const char *status)
{
    return cJSON_AddStringToObject(body, "status", status) && cJSON_AddStringToObject(body, "app_id", id) &&
           (!job[0] || cJSON_AddStringToObject(body, "job_id", job)) ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t launch(claw_app_service_handle_t h, const claw_app_voice_request_t *request, const char *id,
                        const cJSON *args, bool invoke, cJSON *body, claw_result_handle_t *result)
{
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(args, "payload");
    const cJSON *wait = cJSON_GetObjectItemCaseSensitive(args, "wait_ready");
    const char *command = string(args, "command");
    int count = cJSON_GetArraySize(args);
    if (invoke ? (!app_registry_id_is_valid(command) || (payload && !cJSON_IsObject(payload)) || count != 3 + !!payload) :
            ((wait && !cJSON_IsBool(wait)) || count != 2 + !!wait)) {
        return ESP_ERR_INVALID_ARG;
    }
    app_voice_launch_t spec = {.request = request, .command = command, .payload = payload};
    char *json = invoke ? (payload ? cJSON_PrintUnformatted(payload) : strdup("{}")) : NULL;
    if (invoke && !json) {
        return ESP_ERR_NO_MEM;
    }
    // Refuse an oversized packet before any automatic start.
    if (invoke && strlen(json) + strlen(command) + sizeof("{\"command\":\"\",\"payload\":,\"command_id\":\"\"}") +
            CLAW_APP_COMMAND_ID_SIZE - 1 > CLAW_APP_COMMAND_BYTES) {
        free(json);
        return ESP_ERR_INVALID_SIZE;
    }
    claw_lua_job_id_t job;
    esp_err_t err = app_voice_launch(h, id, &spec, job);
    if (err == ESP_OK && !request->stop_requested(request->ctx)) {
        if (!spec.background && request->opened && (!invoke || !spec.reused)) {
            request->opened(request->opened_ctx, (uint32_t)request->execution->session_id, id);
        }
        if (invoke) {
            err = app_voice_invoke(h, id, job, &spec, json, result);
        } else {
            const char *status = spec.reused ? "already_running" : "started";
            if (cJSON_IsTrue(wait)) {
                int64_t until = esp_timer_get_time() + APP_READY_WAIT_US;
                do {
                    claw_lua_job_id_t current;
                    err = app_voice_state(h, id, request, false, current, &status);
                    if (err != ESP_OK || strcmp(current, job) || !strcmp(status, "stopping")) {
                        err = APP_VOICE_EXITED;
                        break;
                    }
                    if (!strcmp(status, "ready")) {
                        break;
                    }
                    status = "starting";
                    vTaskDelay(pdMS_TO_TICKS(APP_READY_CHECK_MS) + 1);
                } while (!request->stop_requested(request->ctx) && esp_timer_get_time() < until);
            }
            if (err == ESP_OK) {
                err = status_reply(body, id, job, status);
            }
        }
    } else if (err == ESP_OK) {
        err = ESP_ERR_TIMEOUT;
    }
    free(json);
    return err;
}

static esp_err_t execute(claw_app_service_handle_t h, const claw_app_voice_request_t *request, const cJSON *args,
                         cJSON *body, claw_result_handle_t *result)
{
    const char *action = string(args, "action"), *id = string(args, "app_id");
    int count = cJSON_GetArraySize(args);
    if (!action || !cJSON_IsObject(args)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(action, "list")) {
        const cJSON *cursor = cJSON_GetObjectItemCaseSensitive(args, "cursor");
        if (count != 1 + !!cursor || (cursor && (!cJSON_IsNumber(cursor) || !(cursor->valuedouble >= 0 &&
                                                                              cursor->valuedouble <= UINT32_MAX) || trunc(cursor->valuedouble) != cursor->valuedouble))) {
            return ESP_ERR_INVALID_ARG;
        }
        return list_apps(h, cursor ? (uint32_t)cursor->valuedouble : 0, body);
    }
    if (!app_registry_id_is_valid(id)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(action, "command_result")) {
        const char *command_id = string(args, "command_id");
        if (count != 3 || !command_id || strlen(command_id) != CLAW_APP_COMMAND_ID_SIZE - 1) {
            return ESP_ERR_INVALID_ARG;
        }
        // The original instance may have stopped or been uninstalled.
        return app_voice_command_result(h, request, id, command_id, result);
    }
    if (!strcmp(action, "start") || !strcmp(action, "invoke")) {
        return launch(h, request, id, args, !strcmp(action, "invoke"), body, result);
    }
    bool details = !strcmp(action, "describe"), stop = !strcmp(action, "stop");
    if (count != 2 || (!details && !stop && strcmp(action, "status"))) {
        return ESP_ERR_INVALID_ARG;
    }
    voice_lookup_t lookup = {.id = id, .description = details ? body : NULL};
    esp_err_t err = claw_app_service_foreach_voice(h, describe, &lookup);
    if (err != ESP_OK || !lookup.found) {
        return err == ESP_OK ? ESP_ERR_NOT_FOUND : err;
    }
    if (!details) {
        const char *state;
        claw_lua_job_id_t job;
        err = app_voice_state(h, id, request, stop, job, &state);
        if (err == ESP_OK) {
            err = status_reply(body, id, job, state);
        }
    }
    return err;
}

static const char *error_code(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG: return "invalid_params";
    case ESP_ERR_NOT_FOUND: return "app_not_found";
    case ESP_ERR_NOT_ALLOWED: return "denied";
    case ESP_ERR_INVALID_SIZE: return "payload_too_large";
    case ESP_ERR_NO_MEM: return "no_memory";
    case CLAW_APP_ERR_ENTRY_UNREADABLE: return "app_unreadable";
    case CLAW_LUA_ERR_BUSY: return "busy";
    case APP_VOICE_OFFLINE: return "not_running";
    case APP_VOICE_EXITED: return "app_exited";
    case APP_VOICE_NO_RECEIPT: return "command_not_found";
    case APP_VOICE_UNKNOWN: return "unknown";
    case APP_VOICE_UNDELIVERED: return "not_delivered";
    default: return esp_err_to_name(err);
    }
}

esp_err_t app_voice_execute(claw_app_service_handle_t h, const claw_app_voice_request_t *request,
                            claw_result_handle_t *result)
{
    if (request->stop_requested(request->ctx)) {
        return ESP_ERR_TIMEOUT;
    }
    cJSON *args = cJSON_Parse(request->arguments), *body = cJSON_CreateObject();
    esp_err_t err = body && args ? execute(h, request, args, body, result) : ESP_ERR_NO_MEM;
    cJSON_Delete(args);
    if (!*result) {
        if (err != ESP_OK) {
            cJSON_Delete(body);
            body = cJSON_CreateObject();
            if (!body || !cJSON_AddStringToObject(body, "code", error_code(err))) {
                cJSON_Delete(body);
                return ESP_ERR_NO_MEM;
            }
        }
        *result = claw_result_take(err == ESP_OK ? CLAW_RESULT_VALUE : CLAW_RESULT_ERROR, cJSON_PrintUnformatted(body));
        if (!*result) {
            err = ESP_ERR_NO_MEM;
        }
    }
    cJSON_Delete(body);
    return err;
}
