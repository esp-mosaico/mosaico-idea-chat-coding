/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "claw_utils_file.h"
#include "esp_log.h"

#define XZ_RECORD_FORMAT 1
#define XZ_RECORD_HEADER_BYTES XZ_WIRE_LIMIT

// One atomic record contains a compact JSON header, a newline and the exact Lua source.
// Numeric slot filenames also keep case-sensitive tool names distinct on FAT.
static esp_err_t record_path(claw_xiaozhi_handle_t s, size_t slot, char path[CLAW_LUA_JOB_PATH_SIZE])
{
    int n = snprintf(path, CLAW_LUA_JOB_PATH_SIZE, "%s/%zu.tool", s->script_store_dir, slot);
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
              cJSON_AddBoolToObject(obj, "async", script->async) &&
              (script->strict || cJSON_AddTrueToObject(obj, "untyped"));
    for (size_t i = 0; ok && i < script->parameter_count; ++i) {
        const xz_parameter_t *p = &script->fields[i];
        cJSON *field = cJSON_AddObjectToObject(params, p->name);
        ok = field && cJSON_AddStringToObject(field, "type", p->type) &&
             cJSON_AddStringToObject(field, "description", p->description) &&
             cJSON_AddBoolToObject(field, "required", p->required);
    }
    char *json = ok ? cJSON_PrintUnformatted(obj) : NULL;
    cJSON_Delete(obj);
    return json;
}

esp_err_t xz_store_save(claw_xiaozhi_handle_t s, xz_script_t *script, const char *source)
{
    char path[CLAW_LUA_JOB_PATH_SIZE];
    esp_err_t err = record_path(s, script->slot, path);
    if (err == ESP_OK) {
        err = claw_utils_file_make_parent_dirs(path);
    }
    if (err != ESP_OK) {
        return err == ESP_FAIL && errno == ENOSPC ? XZ_ERR_STORAGE_FULL : err;
    }
    char *header = encode_header(script);
    if (!header) {
        return ESP_ERR_NO_MEM;
    }
    size_t n = strlen(header), bytes = strlen(source);
    if (n > XZ_RECORD_HEADER_BYTES || bytes >= SIZE_MAX - n) {
        cJSON_free(header);
        return ESP_ERR_INVALID_SIZE;
    }
    char *record = malloc(n + 1 + bytes);
    if (record) {
        memcpy(record, header, n);
        record[n] = '\n';
        memcpy(record + n + 1, source, bytes);
        err = claw_utils_file_write_atomic(path, record, n + 1 + bytes);
        if (err == ESP_FAIL && errno == ENOSPC) {
            err = XZ_ERR_STORAGE_FULL;
        }
        script->source_offset = n + 1;
        script->source_bytes = bytes;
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
    const cJSON *untyped = cJSON_GetObjectItemCaseSensitive(obj, "untyped");
    if (!cJSON_IsBool(async) || !cJSON_IsObject(fields) || (untyped && !cJSON_IsBool(untyped))) {
        return false;
    }
    params->async = cJSON_IsTrue(async);
    params->untyped = cJSON_IsTrue(untyped);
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

static esp_err_t decode_header(claw_xiaozhi_handle_t s, size_t slot, const char *header, size_t offset, size_t bytes)
{
    cJSON *obj = cJSON_ParseWithOpts(header, NULL, true);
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
        err = xz_script_restore(s, xz_string(obj, "name"), xz_string(obj, "description"), offset, bytes, ms, params, slot, rev);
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
    FILE *file = fopen(path, "rb");
    if (!file) {
        return ESP_FAIL;
    }
    size_t cap = (size_t)st.st_size < XZ_RECORD_HEADER_BYTES ? (size_t)st.st_size + 1 : XZ_RECORD_HEADER_BYTES + 2;
    char *header = malloc(cap);
    err = header ? ESP_ERR_INVALID_RESPONSE : ESP_ERR_NO_MEM;
    if (header && fgets(header, cap, file)) {
        size_t offset = strlen(header);
        if (offset && header[offset - 1] == '\n' && offset < (size_t)st.st_size) {
            size_t bytes = (size_t)st.st_size - offset;
            header[offset - 1] = 0;
            err = bytes > s->max_script_bytes ? ESP_ERR_INVALID_SIZE : decode_header(s, slot, header, offset, bytes);
        }
    }
    bool read_failed = ferror(file);
    if (fclose(file) != 0 || read_failed) {
        err = ESP_FAIL;
    }
    free(header);
    return err;
}

// The script writer serializes this read with replacement and removal of the slot.
esp_err_t xz_store_read(claw_xiaozhi_handle_t s, const xz_script_t *script, char **source)
{
    char path[CLAW_LUA_JOB_PATH_SIZE];
    esp_err_t err = record_path(s, script->slot, path);
    if (err != ESP_OK) {
        return err;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        return ESP_FAIL;
    }
    size_t size = script->source_bytes;
    char *bytes = malloc(size + 1);
    err = bytes ? ESP_FAIL : ESP_ERR_NO_MEM;
    if (bytes && !fseek(file, script->source_offset, SEEK_SET) && fread(bytes, 1, size, file) == size &&
            fgetc(file) == EOF && !ferror(file) && !memchr(bytes, 0, size)) {
        bytes[size] = 0;
        err = ESP_OK;
    }
    if (fclose(file) != 0) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        *source = bytes;
    } else {
        free(bytes);
    }
    return err;
}

// Remove any stale FAT backup first so recovery cannot resurrect a removed tool.
esp_err_t xz_store_remove(claw_xiaozhi_handle_t s, size_t slot)
{
    char path[CLAW_LUA_JOB_PATH_SIZE];
    esp_err_t err = record_path(s, slot, path);
    if (err != ESP_OK) {
        return err;
    }
    char backup[sizeof(path) + sizeof(".bak")];
    snprintf(backup, sizeof(backup), "%s.bak", path);
    if (unlink(backup) && errno != ENOENT) {
        return ESP_FAIL;
    }
    return !unlink(path) || errno == ENOENT ? ESP_OK : ESP_FAIL;
}

static int compare_slots(const void *a, const void *b)
{
    size_t left = *(const size_t *)a, right = *(const size_t *)b;
    return (left > right) - (left < right);
}

// Gather both committed records and backup-only slots before recovery mutates the directory.
esp_err_t xz_store_load(claw_xiaozhi_handle_t s)
{
    DIR *dir = opendir(s->script_store_dir);
    if (!dir) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    size_t *slots = NULL, count = 0, capacity = 0;
    esp_err_t err = ESP_OK;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            err = errno ? ESP_FAIL : ESP_OK;
            break;
        }
        const char *name = entry->d_name;
        if (!isdigit((unsigned char)*name) || (*name == '0' && isdigit((unsigned char)name[1]))) {
            continue;
        }
        char *end;
        unsigned long slot = strtoul(name, &end, 10);
        if (errno || slot >= SIZE_MAX || (strcasecmp(end, ".tool") && strcasecmp(end, ".tool.bak"))) {
            continue;
        }
        if (capacity == count) {
            capacity = capacity ? 2 * capacity : 1;
            size_t *items = capacity > count && capacity <= SIZE_MAX / sizeof(*slots) ?
                            realloc(slots, capacity * sizeof(*slots)) : NULL;
            if (!items) {
                err = XZ_ERR_INDEX_FULL;
                break;
            }
            slots = items;
        }
        slots[count++] = slot;
    }
    if (closedir(dir) != 0) {
        err = ESP_FAIL;
    }
    if (count) {
        qsort(slots, count, sizeof(*slots), compare_slots);
        s->next_store_slot = slots[count - 1] + 1;
    }
    for (size_t i = 0; err == ESP_OK && i < count; ++i) {
        if (i && slots[i] == slots[i - 1]) {
            continue;
        }
        err = load_slot(s, slots[i]);
        if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_INVALID_RESPONSE || err == XZ_ERR_TOOL_TOO_LARGE) {
            ESP_LOGW("xiaozhi", "Invalid published script in slot %zu: %s", slots[i], esp_err_to_name(err));
            err = ESP_OK;
        }
    }
    free(slots);
    return err;
}
