/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "claw_im_public_sessions.h"
#include <string.h>

static const char *field(const cJSON *object, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
}

// Only cataloged public sessions may be shared with the device's voice peer.
// Do not expose chat addresses, public Web tokens or transcript data in a list.
static bool visible(const claw_im_public_sessions_t *s, const claw_im_session_info_t *info)
{
    return claw_im_catalog_public_metadata(info, s->channel) &&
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

static esp_err_t discard_reservation(const claw_im_public_sessions_t *s, uint32_t id)
{
    const claw_execution_context_t ctx = {.source = CLAW_EXECUTION_SERVICE, .principal = s->channel};
    esp_err_t err = agent_host_session_discard_unused(s->agent, &ctx, id);
    return err == AGENT_HOST_ERR_BUSY || err == ESP_ERR_NOT_FOUND ? ESP_OK : err;
}

esp_err_t claw_im_public_session_prepare(const claw_im_public_sessions_t *s, uint32_t target, claw_im_public_input_t *input)
{
    if (!s || !input) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(input, 0, sizeof(*input));
    const claw_execution_context_t ctx = {.source = CLAW_EXECUTION_SERVICE, .principal = s->channel};
    esp_err_t err = target ? ESP_OK : claw_im_session_get_selected(s->sessions, s->channel, s->chat, &input->previous);
    uint32_t id = target ? target : input->previous;
    if (err == ESP_OK) {
        err = lookup(s, id, &input->info);
    }
    if (err == ESP_OK) {
        err = agent_host_session_open(s->agent, &ctx, id);
    }
    if (target || err != ESP_ERR_NOT_FOUND) {
        return err;
    }
    err = agent_host_session_create(s->agent, &ctx, CLAW_AGENT_SESSION_PERSISTENCE_PERSISTENT, &id);
    if (err != ESP_OK) {
        return err;
    }
    err = agent_host_session_open(s->agent, &ctx, id);
    if (err != ESP_OK) {
        esp_err_t cleanup = discard_reservation(s, id);
        return cleanup != ESP_OK ? cleanup : err;
    }
    input->created = true;
    input->info = (claw_im_session_info_t) {
        .session_id = id
    };
    strlcpy(input->info.channel, s->channel, sizeof(input->info.channel));
    strlcpy(input->info.chat_id, s->chat, sizeof(input->info.chat_id));
    return ESP_OK;
}

esp_err_t claw_im_public_session_finish(const claw_im_public_sessions_t *s, claw_im_public_input_t *input,
                                        const char *prompt, bool accepted)
{
    if (!s || !input || !input->info.session_id || !prompt) {
        return ESP_ERR_INVALID_ARG;
    }
    claw_im_session_info_t *info = &input->info;
    uint32_t id = info->session_id;
    if (!accepted) {
        return input->created ? discard_reservation(s, id) : ESP_OK;
    }
    // Once accepted, even a storage failure must preserve the actual conversation.
    esp_err_t err = claw_im_catalog_note(s->catalog, id, info->channel, info->chat_id, prompt);
    if (err == ESP_OK && input->created) {
        err = claw_im_session_select_if_current(s->sessions, s->channel, s->chat, id, input->previous);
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
    claw_im_public_page_t page;
    err = claw_im_catalog_search_public(s->catalog, s->channel, query, cursor, current, &page);
    if (err != ESP_OK) {
        return err;
    }
    cJSON *list = cJSON_AddArrayToObject(result, "sessions");
    if (!list || !(page.selected ? cJSON_AddNumberToObject(result, "selected_claw_session_id", page.selected) :
                   cJSON_AddNullToObject(result, "selected_claw_session_id"))) {
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < page.count; ++i) {
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !describe(entry, &page.entries[i], page.selected) || !cJSON_AddItemToArray(list, entry)) {
            cJSON_Delete(entry);
            return ESP_ERR_NO_MEM;
        }
    }
    return (page.more ? cJSON_AddNumberToObject(result, "next_cursor", cursor + page.count) :
            cJSON_AddNullToObject(result, "next_cursor")) ? ESP_OK : ESP_ERR_NO_MEM;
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
