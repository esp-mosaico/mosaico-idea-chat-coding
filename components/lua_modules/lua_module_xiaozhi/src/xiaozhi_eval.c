/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <string.h>
#include "xiaozhi_quiet.h"
#include "claw_json.h"
#include "esp_timer.h"

#define EVAL_FRAME_US (XZ_FRAME_MS * 1000)
#define EVAL_WAIT_US (15 * 1000000)
#define EVAL_MAX_CALLS 12

extern const char eval_apps[] asm("_binary_xiaozhi_eval_apps_json_start");

void xz_eval_clear(xz_eval_t *eval)
{
    free(eval->pcm);
    free(eval->stt);
    cJSON_Delete(eval->calls);
    *eval = (xz_eval_t) {
        0
    };
}

bool xz_eval_frame(xz_eval_t *eval, int16_t *frame)
{
    int64_t now = esp_timer_get_time();
    if (!eval->start_us) {
        eval->start_us = now;
        eval->next_us = now + EVAL_FRAME_US;
    }
    if (now < eval->next_us) {
        return false;
    }
    // Simulate a microphone filling one buffer. Never send a burst after a long poll.
    eval->next_us += EVAL_FRAME_US;
    if (eval->next_us <= now) {
        eval->next_us = now + EVAL_FRAME_US;
    }
    const size_t capacity = XZ_INPUT_SAMPLES * sizeof(*frame);
    size_t bytes = eval->bytes - eval->offset;
    if (bytes > capacity) {
        bytes = capacity;
    }
    uint8_t *dst = (uint8_t *)frame;
    memcpy(dst, eval->pcm + eval->offset, bytes);
    memset(dst + bytes, 0, capacity - bytes);
    eval->offset += bytes;
    // The host trims the WAV. Exclude padding in the final packet and subsequent VAD silence.
    if (bytes && eval->offset == eval->bytes) {
        eval->end_us = now - (capacity - bytes) * EVAL_FRAME_US / capacity;
    }
    return true;
}

bool xz_eval_done(const xz_eval_t *eval)
{
    if (eval->terminal) {
        return true;
    }
    // Bound the wait even when the server begins speaking before the last frame.
    int64_t until = eval->end_us ? eval->end_us :
                    eval->start_us + (int64_t)(eval->bytes / sizeof(int16_t)) * 1000000 / XZ_INPUT_HZ;
    return eval->start_us && esp_timer_get_time() >= until + EVAL_WAIT_US;
}

esp_err_t xz_eval_stt(xz_eval_t *eval, const char *text)
{
    if (!eval->stt) {
        eval->stt_us = esp_timer_get_time();
        eval->stt = strdup(text);
    }
    return eval->stt ? ESP_OK : ESP_ERR_NO_MEM;
}

static bool add_copy(cJSON *dst, const char *key, const cJSON *value)
{
    cJSON *copy = value ? cJSON_Duplicate(value, true) : cJSON_CreateNull();
    if (!cJSON_AddItemToObject(dst, key, copy)) {
        cJSON_Delete(copy);
        return false;
    }
    return true;
}

static char *app_lookup(const char *action, const cJSON *args, bool *failed)
{
    cJSON *catalog = cJSON_Parse(eval_apps);
    if (!catalog) {
        return NULL;
    }
    const char *app_id = xz_string(args, "app_id");
    const cJSON *apps = cJSON_GetObjectItemCaseSensitive(catalog, "describe");
    const cJSON *app = app_id ? cJSON_GetObjectItemCaseSensitive(apps, app_id) : NULL;
    const cJSON *cursor = cJSON_GetObjectItemCaseSensitive(args, "cursor");
    int count = cJSON_GetArraySize(args);
    uint32_t offset = 0;
    bool list = !strcmp(action, "list");
    bool valid = list ? count == 1 + !!cursor && (!cursor || xz_uint(cursor, 0, &offset)) :
                 count == 2 && app_id && *app_id;
    char *result = NULL;
    if (!valid || (!list && !app)) {
        *failed = true;
        cJSON *error = cJSON_AddObjectToObject(catalog, "failure");
        if (cJSON_AddStringToObject(error, "code", valid ? "not_found" : "invalid_params")) {
            result = cJSON_PrintUnformatted(error);
        }
    } else if (list) {
        cJSON *page = cJSON_GetObjectItemCaseSensitive(catalog, "list");
        cJSON *entries = cJSON_GetObjectItemCaseSensitive(page, "apps");
        while (offset && cJSON_GetArraySize(entries)) {
            cJSON_DeleteItemFromArray(entries, 0);
            --offset;
        }
        result = cJSON_PrintUnformatted(page);
    } else if (!strcmp(action, "describe")) {
        result = cJSON_PrintUnformatted(app);
    } else {
        cJSON *status = cJSON_AddObjectToObject(catalog, "status");
        if (cJSON_AddStringToObject(status, "app_id", app_id) && cJSON_AddStringToObject(status, "status", "stopped")) {
            result = cJSON_PrintUnformatted(status);
        }
    }
    cJSON_Delete(catalog);
    return result;
}

esp_err_t xz_eval_call(xz_eval_t *eval, const cJSON *id, const cJSON *params, char **reply, bool *failed)
{
    int64_t now = esp_timer_get_time();
    if (cJSON_GetArraySize(eval->calls) >= EVAL_MAX_CALLS) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (params && !claw_json_tree_valid(params)) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *name = xz_string(params, "name");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
    const char *action = xz_string(args, "action");
    bool discovery = name && !strcmp(name, XZ_APPS_TOOL) && action &&
                     (!strcmp(action, "list") || !strcmp(action, "describe") || !strcmp(action, "status"));
    cJSON *call = cJSON_CreateObject();
    if (!cJSON_AddNumberToObject(call, "at_us", now) || !add_copy(call, "id", id) ||
            !add_copy(call, "name", cJSON_GetObjectItemCaseSensitive(params, "name")) ||
            !add_copy(call, "arguments", args) || !cJSON_AddBoolToObject(call, "discovery", discovery) ||
            !cJSON_AddItemToArray(eval->calls, call)) {
        cJSON_Delete(call);
        return ESP_ERR_NO_MEM;
    }
    eval->terminal = !discovery;
    *failed = false;
    *reply = discovery ? app_lookup(action, args, failed) : NULL;
    return discovery && !*reply ? ESP_ERR_NO_MEM : ESP_OK;
}

esp_err_t xz_eval_snapshot(const xz_eval_t *eval, cJSON *out)
{
    bool ok = cJSON_AddNumberToObject(out, "start_us", eval->start_us) &&
              cJSON_AddNumberToObject(out, "end_us", eval->end_us) &&
              cJSON_AddNumberToObject(out, "stt_us", eval->stt_us) &&
              cJSON_AddNumberToObject(out, "reply_us", eval->reply_us) &&
              cJSON_AddNumberToObject(out, "consumed_bytes", eval->offset) &&
              cJSON_AddStringToObject(out, "stt", eval->stt ? eval->stt : "") &&
              cJSON_AddBoolToObject(out, "cancelled", eval->cancelled) &&
              add_copy(out, "calls", eval->calls);
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
}
