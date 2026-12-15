/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "claw_im_public_sessions.h"
#include <string.h>

#define PUBLIC_SESSION_PAGE_SIZE 4

static const char *field(const cJSON *object, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
}

// Only cataloged public sessions may be shared with the device's voice peer.
// Do not expose chat addresses, public Web tokens or transcript data in a list.
static bool visible(const claw_im_public_sessions_t *s, const claw_im_session_info_t *info)
{
    return !info->agent_id && info->channel[0] &&
           (info->title[0] || !strcmp(info->channel, s->channel)) &&
           !agent_host_session_is_private(s->agent, info->session_id);
}

static esp_err_t lookup(const claw_im_public_sessions_t *s, uint32_t id, claw_im_session_info_t *info)
{
    esp_err_t err = claw_im_catalog_get_by_session_id(s->catalog, id, info);
    return err == ESP_OK && !visible(s, info) ? ESP_ERR_NOT_ALLOWED : err;
}

static esp_err_t create_selected(const claw_im_public_sessions_t *s, const char *title, claw_im_session_info_t *info)
{
    esp_err_t err = claw_im_catalog_create_chat(s->catalog, s->channel, s->chat, title, info);
    if (err != ESP_OK) {
        return err;
    }
    err = claw_im_session_select(s->sessions, s->channel, s->chat, info->session_id);
    if (err != ESP_OK) {
        esp_err_t cleanup = claw_im_catalog_delete_session(s->catalog, info->id);
        if (cleanup != ESP_OK) {
            return cleanup;
        }
    }
    return err;
}

esp_err_t claw_im_public_session_prepare(const claw_im_public_sessions_t *s, uint32_t target, const char *prompt, claw_im_session_info_t *info)
{
    if (!s || !prompt || !info) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t id = target;
    esp_err_t err = id ? ESP_OK : claw_im_session_get_selected(s->sessions, s->channel, s->chat, &id);
    if (err == ESP_OK) {
        err = lookup(s, id, info);
    }
    if (err == ESP_OK) {
        const claw_execution_context_t ctx = {.source = CLAW_EXECUTION_SERVICE, .principal = s->channel};
        err = agent_host_session_open(s->agent, &ctx, id);
    }
    if (!target && err == ESP_ERR_NOT_FOUND) {
        return create_selected(s, prompt, info);
    }
    // Catalog note preserves the original source and any existing title.
    if (err == ESP_OK) {
        err = claw_im_catalog_note(s->catalog, id, info->channel, info->chat_id, prompt);
    }
    return err == ESP_OK ? lookup(s, id, info) : err;
}

static bool number_arg(const cJSON *number, uint32_t min, uint32_t *out)
{
    if (!cJSON_IsNumber(number) || !(number->valuedouble >= min && number->valuedouble <= UINT32_MAX) ||
            (uint32_t)number->valuedouble != number->valuedouble) {
        return false;
    }
    *out = (uint32_t)number->valuedouble;
    return true;
}

static bool describe(cJSON *obj, const claw_im_session_info_t *info, uint32_t current)
{
    return cJSON_AddNumberToObject(obj, "claw_session_id", info->session_id) &&
           cJSON_AddStringToObject(obj, "title", info->title) &&
           cJSON_AddStringToObject(obj, "source", info->channel) &&
           cJSON_AddBoolToObject(obj, "current", info->session_id == current);
}

static esp_err_t list_sessions(const claw_im_public_sessions_t *s, const char *query, uint32_t cursor, cJSON *result)
{
    uint32_t current = 0;
    esp_err_t err = claw_im_session_get_selected(s->sessions, s->channel, s->chat, &current);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return err;
    }
    cJSON *list = cJSON_AddArrayToObject(result, "sessions");
    if (!list || !(current ? cJSON_AddNumberToObject(result, "selected_claw_session_id", current) :
                   cJSON_AddNullToObject(result, "selected_claw_session_id"))) {
        return ESP_ERR_NO_MEM;
    }
    cJSON *page = NULL;
    err = claw_im_catalog_search(s->catalog, query, cursor, PUBLIC_SESSION_PAGE_SIZE, &page);
    if (err != ESP_OK) {
        return err;
    }
    const cJSON *item;
    cJSON_ArrayForEach(item, cJSON_GetObjectItem(page, "items")) {
        claw_im_session_info_t info;
        err = claw_im_catalog_get(s->catalog, field(item, "session"), &info);
        if (err == ESP_ERR_NOT_FOUND) {
            err = ESP_OK;
            continue;
        }
        if (err != ESP_OK) {
            break;
        }
        if (!visible(s, &info)) {
            continue;
        }
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !describe(entry, &info, current) || !cJSON_AddItemToArray(list, entry)) {
            cJSON_Delete(entry);
            err = ESP_ERR_NO_MEM;
            break;
        }
    }
    bool more = cJSON_IsTrue(cJSON_GetObjectItem(page, "has_more"));
    if (err == ESP_OK && !(more ? cJSON_AddNumberToObject(result, "next_cursor",
                                                          cJSON_GetNumberValue(cJSON_GetObjectItem(page, "next_cursor"))) : cJSON_AddNullToObject(result, "next_cursor"))) {
        err = ESP_ERR_NO_MEM;
    }
    cJSON_Delete(page);
    return err;
}

// Check the exact field set for each action, including duplicate JSON keys.
esp_err_t claw_im_public_session_command(const claw_im_public_sessions_t *s, const cJSON *args, cJSON **out)
{
    if (!s || !cJSON_IsObject(args) || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    const char *action = field(args, "action");
    if (!action) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_ERR_INVALID_ARG;
    claw_im_session_info_t info;
    int count = cJSON_GetArraySize(args);
    if (!strcmp(action, "list")) {
        const char *query = field(args, "query");
        const cJSON *number = cJSON_GetObjectItemCaseSensitive(args, "cursor");
        uint32_t cursor = 0;
        if (count == 1 + !!query + !!number && (!query || strlen(query) < CLAW_SESSION_TITLE_SIZE) &&
                (!number || number_arg(number, 0, &cursor))) {
            err = list_sessions(s, query, cursor, result);
        }
    } else if (!strcmp(action, "select")) {
        uint32_t id;
        if (count == 2 && number_arg(cJSON_GetObjectItemCaseSensitive(args, "claw_session_id"), 1, &id)) {
            err = lookup(s, id, &info);
            if (err == ESP_OK) {
                err = claw_im_session_select(s->sessions, s->channel, s->chat, id);
            }
        }
    } else if (!strcmp(action, "create")) {
        const char *title = field(args, "title");
        if (count == 1 + !!title && (!title || (title[strspn(title, " \t\r\n")] && strlen(title) < CLAW_SESSION_TITLE_SIZE))) {
            err = create_selected(s, title, &info);
        }
    }
    if (err == ESP_OK && strcmp(action, "list") && !describe(result, &info, info.session_id)) {
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        cJSON_Delete(result);
    } else {
        *out = result;
    }
    return err;
}
