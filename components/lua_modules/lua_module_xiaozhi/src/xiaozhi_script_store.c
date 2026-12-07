/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "claw_utils_file.h"
#include "esp_log.h"

#define XZ_RECORD_FORMAT 1
#define XZ_RECORD_HEADER_BYTES XZ_WIRE_LIMIT

// One atomic record contains a compact JSON header, a newline and the exact Lua source.
// Numeric slot filenames also keep case-sensitive tool names distinct on FAT.
static esp_err_t record_path(claw_xiaozhi_handle_t s, size_t slot, char path[CLAW_LUA_JOB_PATH_SIZE])
{
    int n = snprintf(path, CLAW_LUA_JOB_PATH_SIZE, "%s/%u.tool", s->script_store_dir, (unsigned)slot);
    return n > 0 && n < CLAW_LUA_JOB_PATH_SIZE ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static char *encode_header(const xz_script_t *script)
{
    cJSON *obj = cJSON_CreateObject();
    cJSON *params = cJSON_AddObjectToObject(obj, "parameters");
    bool ok = params && cJSON_AddNumberToObject(obj, "format", XZ_RECORD_FORMAT) &&
              cJSON_AddNumberToObject(obj, "revision", script->revision) &&
              cJSON_AddStringToObject(obj, "name", script->name) &&
              cJSON_AddStringToObject(obj, "description", script->description) &&
              cJSON_AddNumberToObject(obj, "timeout_ms", script->timeout_ms) &&
              cJSON_AddBoolToObject(obj, "async", script->parameters.async);
    for (size_t i = 0; ok && i < script->parameters.count; ++i) {
        const xz_parameter_t *p = &script->parameters.fields[i];
        cJSON *field = cJSON_AddObjectToObject(params, p->name);
        ok = field && cJSON_AddStringToObject(field, "type", p->type) &&
             cJSON_AddStringToObject(field, "description", p->description) &&
             cJSON_AddBoolToObject(field, "required", p->required);
    }
    char *json = ok ? cJSON_PrintUnformatted(obj) : NULL;
    cJSON_Delete(obj);
    return json;
}

esp_err_t xz_store_save(claw_xiaozhi_handle_t s, const xz_script_t *script)
{
    char path[CLAW_LUA_JOB_PATH_SIZE];
    esp_err_t err = record_path(s, script->slot, path);
    if (err == ESP_OK) {
        err = claw_utils_file_make_parent_dirs(path);
    }
    if (err != ESP_OK) {
        return err;
    }
    char *header = encode_header(script);
    if (!header) {
        return ESP_ERR_NO_MEM;
    }
    size_t n = strlen(header), bytes = strlen(script->source);
    if (n > XZ_RECORD_HEADER_BYTES || bytes >= SIZE_MAX - n) {
        cJSON_free(header);
        return ESP_ERR_INVALID_SIZE;
    }
    char *record = malloc(n + 1 + bytes);
    if (record) {
        memcpy(record, header, n);
        record[n] = '\n';
        memcpy(record + n + 1, script->source, bytes);
        err = claw_utils_file_write_atomic(path, record, n + 1 + bytes);
        free(record);
    } else {
        err = ESP_ERR_NO_MEM;
    }
    cJSON_free(header);
    return err;
}

static bool decode_parameters(const cJSON *obj, xz_parameters_t *params)
{
    const cJSON *async = cJSON_GetObjectItemCaseSensitive(obj, "async");
    const cJSON *fields = cJSON_GetObjectItemCaseSensitive(obj, "parameters");
    if (!cJSON_IsBool(async) || !cJSON_IsObject(fields)) {
        return false;
    }
    params->async = cJSON_IsTrue(async);
    const cJSON *field;
    cJSON_ArrayForEach(field, fields) {
        const char *type = xz_string(field, "type"), *desc = xz_string(field, "description");
        const cJSON *required = cJSON_GetObjectItemCaseSensitive(field, "required");
        if (params->count == XZ_PARAM_LIMIT || !field->string || !type || !desc || !cJSON_IsBool(required)) {
            return false;
        }
        xz_parameter_t *p = &params->fields[params->count++];
        p->required = cJSON_IsTrue(required);
        if (strlcpy(p->name, field->string, sizeof(p->name)) >= sizeof(p->name) ||
                strlcpy(p->type, type, sizeof(p->type)) >= sizeof(p->type) ||
                strlcpy(p->description, desc, sizeof(p->description)) >= sizeof(p->description)) {
            return false;
        }
    }
    return true;
}

static esp_err_t decode_record(claw_xiaozhi_handle_t s, size_t slot, char *record, size_t size)
{
    char *source = memchr(record, '\n', size);
    if (!source || (size_t)(source - record) > XZ_RECORD_HEADER_BYTES || memchr(record, 0, size)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *source++ = 0;
    cJSON *obj = cJSON_ParseWithOpts(record, NULL, true);
    xz_parameters_t *params = calloc(1, sizeof(*params));
    if (!params) {
        cJSON_Delete(obj);
        return ESP_ERR_NO_MEM;
    }
    uint32_t format, ms, rev;
    esp_err_t err = ESP_ERR_INVALID_RESPONSE;
    if (obj && xz_uint(cJSON_GetObjectItemCaseSensitive(obj, "format"), 1, &format) && format == XZ_RECORD_FORMAT &&
            xz_uint(cJSON_GetObjectItemCaseSensitive(obj, "revision"), 1, &rev) && rev <= INT32_MAX &&
            xz_uint(cJSON_GetObjectItemCaseSensitive(obj, "timeout_ms"), 1, &ms) && decode_parameters(obj, params)) {
        err = xz_script_restore(s, xz_string(obj, "name"), xz_string(obj, "description"), source, ms, params, slot, rev);
    }
    free(params);
    cJSON_Delete(obj);
    return err;
}

static esp_err_t load_slot(claw_xiaozhi_handle_t s, size_t slot)
{
    char path[CLAW_LUA_JOB_PATH_SIZE];
    esp_err_t err = record_path(s, slot, path);
    if (err == ESP_OK) {
        err = claw_utils_file_restore_backup(path);
    }
    if (err != ESP_OK) {
        return err;
    }
    struct stat st;
    if (stat(path, &st)) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 ||
            (uint64_t)st.st_size > (uint64_t)s->max_script_bytes + XZ_RECORD_HEADER_BYTES + 1 || (uint64_t)st.st_size >= SIZE_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t size = (size_t)st.st_size;
    char *record = malloc(size + 1);
    if (!record) {
        return ESP_ERR_NO_MEM;
    }
    FILE *f = fopen(path, "rb");
    bool read_ok = f && fread(record, 1, size, f) == size;
    if (f && fclose(f) != 0) {
        read_ok = false;
    }
    record[size] = 0;
    err = read_ok ? decode_record(s, slot, record, size) : ESP_FAIL;
    free(record);
    return err;
}

esp_err_t xz_store_load(claw_xiaozhi_handle_t s)
{
    struct stat st;
    if (stat(s->script_store_dir, &st) != 0) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    for (size_t i = 0; i < XZ_TOOL_LIMIT; ++i) {
        esp_err_t err = load_slot(s, i);
        if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_INVALID_RESPONSE) {
            ESP_LOGW("xiaozhi", "Invalid published script in slot %u: %s", (unsigned)i, esp_err_to_name(err));
        } else if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
