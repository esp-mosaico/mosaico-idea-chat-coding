/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xz_script_private.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "claw_task.h"
#include "esp_heap_caps.h"

#define XZ_STATUS_TIMEOUT_MS 5000
#define XZ_READ_STACK (8 * 1024)
#define XZ_READ_PRIORITY 4

static bool identifier(const char *value)
{
    for (const char *p = value; *p; ++p) {
        if (!isalnum((unsigned char) * p) && *p != '_' && *p != '.' && *p != '-') {
            return false;
        }
    }
    return *value != 0;
}

// A NULL value checks the declaration alone.
static bool matches(const char *type, const cJSON *v)
{
    if (!strcmp(type, "integer")) {
        return !v || (cJSON_IsNumber(v) && v->valueint == v->valuedouble);
    }
    if (!strcmp(type, "number")) {
        return !v || (cJSON_IsNumber(v) && isfinite(v->valuedouble));
    }
    if (!strcmp(type, "string")) {
        return !v || cJSON_IsString(v);
    }
    if (!strcmp(type, "boolean")) {
        return !v || cJSON_IsBool(v);
    }
    if (!strcmp(type, "object")) {
        return !v || cJSON_IsObject(v);
    }
    if (!strcmp(type, "array")) {
        return !v || cJSON_IsArray(v);
    }
    return false;
}

static bool fields_accept(const xz_parameter_t *fields, size_t count, const cJSON *args)
{
    if (args && !cJSON_IsObject(args)) {
        return false;
    }
    int present = 0;
    for (size_t i = 0; i < count; ++i) {
        const xz_parameter_t *p = &fields[i];
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, p->name);
        if ((!v && p->required) || !matches(p->type, v)) {
            return false;
        }
        present += v != NULL;
    }
    // Count all members to reject both duplicate and undeclared keys.
    return present == cJSON_GetArraySize(args);
}

bool xz_parameters_accept(const xz_parameters_t *params, const cJSON *args)
{
    return fields_accept(params ? params->fields : NULL, params ? params->count : 0, args);
}

bool xz_script_accepts(const xz_script_t *script, const cJSON *args)
{
    return script->strict ? fields_accept(script->fields, script->parameter_count, args) : !args || cJSON_IsObject(args);
}

static int compare_parameters(const void *a, const void *b)
{
    return strcmp(((const xz_parameter_t *)a)->name, ((const xz_parameter_t *)b)->name);
}

static size_t script_index(xz_scripts_t s, const char *name)
{
    size_t i = 0;
    while (i < s->script_count && strcmp(s->scripts[i]->name, name)) {
        ++i;
    }
    return i;
}

static bool parse_cursor(xz_scripts_t s, const char *token, size_t *index)
{
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "%" PRIu32 "-", s->catalogue_generation);
    if (strncmp(token, prefix, strlen(prefix))) {
        return false;
    }
    const char *digits = token + strlen(prefix);
    char *end;
    errno = 0;
    unsigned long offset = strtoul(digits, &end, 10);
    if (!isdigit((unsigned char) * digits) || *end || errno || offset >= s->script_count) {
        return false;
    }
    *index = offset;
    return true;
}

static esp_err_t add_cursor(xz_scripts_t s, cJSON *result, const char *key, size_t index)
{
    char token[48];
    snprintf(token, sizeof(token), "%" PRIu32 "-%zu", s->catalogue_generation, index);
    return cJSON_AddStringToObject(result, key, token) ? ESP_OK : ESP_ERR_NO_MEM;
}

xz_script_t *xz_script_acquire(xz_scripts_t s, const char *name)
{
    if (!name) {
        return NULL;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    size_t index = script_index(s, name);
    xz_script_t *script = index < s->script_count ? s->scripts[index] : NULL;
    if (script) {
        atomic_fetch_add(&script->refs, 1);
    }
    xSemaphoreGive(s->mutex);
    return script;
}

void xz_script_release(xz_script_t *script)
{
    if (script && atomic_fetch_sub(&script->refs, 1) == 1) {
        free(script->path);
        free(script);
    }
}

static esp_err_t make_script(const char *name, const char *desc, const char *path, bool published,
                             uint32_t ms, const xz_parameters_t *params, xz_script_t **out)
{
    if (!name || !identifier(name) || !desc || !*desc ||
            (!published && (!path || *path != '/')) || (published && !strcmp(name, XZ_STATUS_TOOL)) ||
            !ms || ms > XZ_TOOL_MAX_TIMEOUT_MS || (params && (params->count > XZ_PARAM_LIMIT || (params->untyped && (params->async || params->count))))) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t count = params ? params->count : 0;
    size_t bytes = sizeof(xz_script_t) + count * sizeof(xz_parameter_t);
    xz_script_t *script = heap_caps_calloc_prefer(1, bytes, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!script) {
        return XZ_ERR_INDEX_FULL;
    }
    atomic_init(&script->refs, 1);
    *out = script;
    if (strlcpy(script->name, name, sizeof(script->name)) >= sizeof(script->name) ||
            strlcpy(script->description, desc, sizeof(script->description)) >= sizeof(script->description) ||
            (path && strlen(path) >= CLAW_LUA_JOB_PATH_SIZE)) {
        return published ? XZ_ERR_TOOL_TOO_LARGE : ESP_ERR_INVALID_ARG;
    }
    if (path) {
        script->path = strdup(path);
        if (!script->path) {
            return XZ_ERR_INDEX_FULL;
        }
    }
    script->timeout_ms = ms;
    script->strict = !params || !params->untyped;
    if (params) {
        script->parameter_count = count;
        script->async = params->async;
        memcpy(script->fields, params->fields, count * sizeof(xz_parameter_t));
        xz_parameter_t *fields = script->fields;
        qsort(fields, params->count, sizeof(*fields), compare_parameters);
        for (size_t i = 0; i < params->count; ++i) {
            if (!identifier(fields[i].name) || !matches(fields[i].type, NULL) || !*fields[i].description ||
                    (i && !strcmp(fields[i - 1].name, fields[i].name))) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }
    return ESP_OK;
}

static size_t index_bytes(const xz_script_t *script)
{
    return sizeof(*script) + script->parameter_count * sizeof(xz_parameter_t) + (script->path ? strlen(script->path) + 1 : 0);
}

// All mutations hold script_writer. Readers of the pointer array also hold the index mutex.
static esp_err_t reserve_script(xz_scripts_t s, size_t count, size_t metadata)
{
    size_t capacity = s->script_capacity;
    if (count > capacity) {
        capacity = capacity ? 2 * capacity : 1;
    }
    if (metadata > CONFIG_XIAOZHI_SCRIPT_INDEX_BYTES ||
            capacity > (CONFIG_XIAOZHI_SCRIPT_INDEX_BYTES - metadata) / sizeof(*s->scripts)) {
        return XZ_ERR_INDEX_FULL;
    }
    if (capacity == s->script_capacity) {
        return ESP_OK;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_script_t **items = realloc(s->scripts, capacity * sizeof(*items));
    if (items) {
        s->scripts = items;
        s->script_capacity = capacity;
    }
    xSemaphoreGive(s->mutex);
    return items ? ESP_OK : XZ_ERR_INDEX_FULL;
}

static esp_err_t install_script(xz_scripts_t s, xz_script_t *script, bool restoring, const char *source, uint32_t *revision)
{
    size_t i = script_index(s, script->name);
    xz_script_t *old = i < s->script_count ? s->scripts[i] : NULL;
    if (old && (restoring || (!!old->revision != (source != NULL)))) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t metadata = s->script_bytes - (old ? index_bytes(old) : 0) + index_bytes(script);
    bool same_schema = old && old->strict == script->strict && !strcmp(old->description, script->description) &&
                       old->async == script->async && old->parameter_count == script->parameter_count &&
                       !memcmp(old->fields, script->fields, script->parameter_count * sizeof(xz_parameter_t));
    esp_err_t capacity_err = reserve_script(s, s->script_count + !old, metadata);
    if (capacity_err != ESP_OK) {
        return capacity_err;
    }
    if (revision) {
        if (same_schema && old->timeout_ms == script->timeout_ms) {
            char *previous = NULL;
            esp_err_t err = xz_store_read(s, old, &previous);
            if (err != ESP_OK) {
                return err;
            }
            bool same = !strcmp(previous, source);
            free(previous);
            if (same) {
                *revision = old->revision;
                return ESP_OK;
            }
        }
        if (old && old->revision == INT32_MAX) {
            return ESP_ERR_INVALID_STATE;
        }
        script->revision = old ? old->revision + 1 : 1;
        script->slot = old ? old->slot : s->next_store_slot;
        if (script->slot == SIZE_MAX) {
            return XZ_ERR_INDEX_FULL;
        }
        esp_err_t err = xz_store_save(s, script, source);
        if (err != ESP_OK) {
            return err;
        }
        if (!old) {
            ++s->next_store_slot;
        }
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (!same_schema) {
        ++s->catalogue_generation;
    }
    atomic_fetch_add(&script->refs, 1);
    s->scripts[i] = script;
    s->script_count += !old;
    s->script_bytes = metadata;
    xSemaphoreGive(s->mutex);
    xz_script_release(old);
    if (!same_schema) {
        s->changed(s->ctx);
    }
    if (revision) {
        *revision = script->revision;
    }
    return ESP_OK;
}

typedef struct {
    size_t slot, offset, bytes;
    uint32_t revision;
} stored_record_t;

static esp_err_t register_script(xz_scripts_t s, const char *name, const char *desc, const char *path,
                                 const char *source, uint32_t ms, const xz_parameters_t *params,
                                 const stored_record_t *stored, uint32_t *revision)
{
    if (!s || !name || (source && (!*source || strlen(source) > s->max_script_bytes))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!path && s->reserved(s->ctx, name, stored != NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    xz_script_t *script = NULL;
    esp_err_t err = make_script(name, desc, path, source || stored, ms, params, &script);
    if (err == ESP_OK) {
        err = s->measure(script, &script->schema_bytes);
    }
    if (err == ESP_OK) {
        if (stored) {
            script->slot = stored->slot;
            script->revision = stored->revision;
            script->source_offset = stored->offset;
            script->source_bytes = stored->bytes;
        }
        xSemaphoreTake(s->script_writer, portMAX_DELAY);
        err = install_script(s, script, stored != NULL, source, revision);
        xSemaphoreGive(s->script_writer);
    }
    xz_script_release(script);
    return err;
}

static esp_err_t init_status_tool(xz_scripts_t s, const char *path)
{
    static const xz_parameters_t status_params = {
        .async = true, .count = 1,
        .fields = {{.name = "include_memory", .type = "boolean", .description = "设为 true 时附带内存使用情况，默认 false。"}}
    };
    return register_script(s, XZ_STATUS_TOOL, "读取本机芯片、固件、重启原因和运行时间。", path, NULL,
                           XZ_STATUS_TIMEOUT_MS, &status_params, NULL, NULL);
}

esp_err_t xz_script_publish(xz_scripts_t s, const char *name, const char *desc, const char *source,
                            uint32_t ms, const xz_parameters_t *params, uint32_t *revision)
{
    if (!source || !revision) {
        return ESP_ERR_INVALID_ARG;
    }
    return register_script(s, name, desc, NULL, source, ms, params, NULL, revision);
}

esp_err_t xz_script_restore(xz_scripts_t s, const char *name, const char *desc, size_t offset, size_t bytes,
                            uint32_t ms, const xz_parameters_t *params, size_t slot, uint32_t revision)
{
    const stored_record_t stored = {.slot = slot, .offset = offset, .bytes = bytes, .revision = revision};
    return register_script(s, name, desc, NULL, NULL, ms, params, &stored, NULL);
}

esp_err_t xz_script_unpublish(xz_scripts_t s, const char *name)
{
    xSemaphoreTake(s->script_writer, portMAX_DELAY);
    size_t i = script_index(s, name);
    xz_script_t *script = i < s->script_count ? s->scripts[i] : NULL;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (script && script->revision) {
        err = xz_store_remove(s, script->slot);
        if (err == ESP_OK) {
            xSemaphoreTake(s->mutex, portMAX_DELAY);
            --s->script_count;
            s->script_bytes -= index_bytes(script);
            memmove(s->scripts + i, s->scripts + i + 1, (s->script_count - i) * sizeof(*s->scripts));
            ++s->catalogue_generation;
            xSemaphoreGive(s->mutex);
            xz_script_release(script);
            s->changed(s->ctx);
        }
    }
    xSemaphoreGive(s->script_writer);
    return err;
}

esp_err_t xz_scripts_page(xz_scripts_t s, const char *cursor, cJSON *result, const char *next_key,
                          xz_visit_fn visit, void *ctx)
{
    size_t i = 0;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = cursor && !parse_cursor(s, cursor, &i) ? ESP_ERR_INVALID_ARG : ESP_OK;
    for (; err == ESP_OK && i < s->script_count; ++i) {
        err = visit(ctx, s->scripts[i]);
        if (err == ESP_ERR_NOT_FINISHED) {
            err = add_cursor(s, result, next_key, i);
            break;
        }
    }
    xSemaphoreGive(s->mutex);
    return err;
}

#define XZ_MANAGEMENT_PAGE_SIZE 6

static esp_err_t list_entry(void *ctx, const xz_script_t *script)
{
    cJSON *list = ctx;
    if (!script->revision) {
        return ESP_OK;
    }
    if (cJSON_GetArraySize(list) == XZ_MANAGEMENT_PAGE_SIZE) {
        return ESP_ERR_NOT_FINISHED;
    }
    cJSON *item = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(list, item)) {
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    return cJSON_AddStringToObject(item, "name", script->name) &&
           cJSON_AddStringToObject(item, "description", script->description) &&
           cJSON_AddNumberToObject(item, "revision", script->revision) &&
           cJSON_AddBoolToObject(item, "async", script->async) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t xz_script_list(xz_scripts_t s, const char *cursor, cJSON *result)
{
    cJSON *list = cJSON_AddArrayToObject(result, "scripts");
    return list ? xz_scripts_page(s, cursor, result, "next_cursor", list_entry, list) : ESP_ERR_NO_MEM;
}

void xz_scripts_free(xz_scripts_t s)
{
    if (!s) {
        return;
    }
    if (s->mutex) {
        vSemaphoreDelete(s->mutex);
    }
    for (size_t i = 0; i < s->script_count; ++i) {
        xz_script_release(s->scripts[i]);
    }
    free(s->scripts);
    free(s->script_store_dir);
    if (s->script_writer) {
        vSemaphoreDelete(s->script_writer);
    }
    free(s);
}

esp_err_t xz_scripts_create(const xz_script_config_t *cfg, xz_scripts_t *out)
{
    if (!cfg || !cfg->reserved || !cfg->changed || !cfg->measure || !cfg->builtin_path ||
            !cfg->max_bytes || !cfg->directory || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    xz_scripts_t s = calloc(1, sizeof(*s));
    if (!s) {
        return ESP_ERR_NO_MEM;
    }
    s->mutex = xSemaphoreCreateMutex();
    s->script_writer = xSemaphoreCreateBinary();
    s->script_store_dir = strdup(cfg->directory);
    if (!s->mutex || !s->script_writer || !s->script_store_dir) {
        xz_scripts_free(s);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s->script_writer);
    s->max_script_bytes = cfg->max_bytes;
    s->reserved = cfg->reserved;
    s->measure = cfg->measure;
    s->changed = cfg->changed;
    s->ctx = cfg->ctx;
    esp_err_t err = init_status_tool(s, cfg->builtin_path);
    if (err == ESP_OK) {
        err = xz_store_load(s);
    }
    if (err != ESP_OK) {
        xz_scripts_free(s);
        return err;
    }
    *out = s;
    return ESP_OK;
}

size_t xz_script_limit(xz_scripts_t s)
{
    return s->max_script_bytes;
}

uint32_t xz_scripts_generation(xz_scripts_t s)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    uint32_t generation = s->catalogue_generation;
    xSemaphoreGive(s->mutex);
    return generation;
}

typedef struct {
    xz_scripts_t registry;
    xz_script_t *script;
    xz_source_fn ready;
    void *ctx;
} pinned_read_t;

static void read_worker(void *ctx)
{
    pinned_read_t *read = ctx;
    char *source = NULL;
    esp_err_t err = xz_store_read(read->registry, read->script, &source);
    xSemaphoreGive(read->registry->script_writer);
    xz_script_release(read->script);
    read->ready(read->ctx, err, source);
    free(source);
    free(read);
    claw_task_delete(NULL);
}

esp_err_t xz_script_read_async(xz_scripts_t s, xz_script_t *script, xz_source_fn ready, void *ctx)
{
    if (!script || !script->revision || !ready) {
        return ESP_ERR_INVALID_ARG;
    }
    // Transfer a binary gate, never a task-owned mutex. If the declaration
    // changed after validation, no bytes from the new revision may be run.
    if (!xSemaphoreTake(s->script_writer, 0)) {
        return XZ_ERR_SCRIPTS_BUSY;
    }
    xz_script_t *current = xz_script_acquire(s, script->name);
    esp_err_t err = XZ_ERR_SCRIPTS_BUSY;
    if (current == script) {
        pinned_read_t *read = malloc(sizeof(*read));
        if (read) {
            *read = (pinned_read_t) {
                .registry = s, .script = current, .ready = ready, .ctx = ctx
            };
            const claw_task_config_t task = {
                .name = "script_read", .stack_size = XZ_READ_STACK, .priority = XZ_READ_PRIORITY,
                .core_id = tskNO_AFFINITY, .stack_policy = CLAW_TASK_STACK_PREFER_PSRAM
            };
            if (claw_task_create(&task, read_worker, read, NULL) == pdPASS) {
                return ESP_OK;
            }
            free(read);
        }
        err = ESP_ERR_NO_MEM;
    }
    xz_script_release(current);
    xSemaphoreGive(s->script_writer);
    return err;
}
