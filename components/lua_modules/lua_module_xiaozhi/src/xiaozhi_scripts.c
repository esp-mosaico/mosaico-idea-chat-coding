/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"

// Allow for two fully escaped IDs and the JSON-RPC envelope including modern serverInfo.
#define XZ_STATUS_TIMEOUT_MS 5000
#define XZ_CATALOGUE_BYTES (XZ_WIRE_LIMIT - 6 * (XZ_RPC_ID_BYTES + XZ_SESSION_BYTES) - 512)

static const struct {
    const char *name, *description, *arg;
    bool required;
} commands[] = {
    {
        XZ_ASK_AGENT, "需要本机 Claw 时发送任务或追问。默认沿用当前会话，首次自动创建。指定 claw_session_id 仅作用于本轮。"
        "done 只结束本轮。published 表示已发布。用户同时要求执行时，按 Claw 返回的调用参数执行一次。若 Claw 提问，转述给用户，再用原会话 ID 发送回答。running 时等设备提示或用户追问再查，勿重发。", "text", true
    },
    {
        XZ_AGENT_SESSIONS, "list 按名称查本机 Claw 会话，可用 next_cursor 翻页。用名称与用户沟通，同名或不明确时先询问。"
        "仅在用户要求时 select 切换默认会话或 create 新建并选中，均不发送消息。", "action", true
    },
    {XZ_GET_AGENT, "收到设备提示 " XZ_AGENT_HINT " N 时，必须用 task_id=N 查询并按实际状态和结果播报。用户可随时查询，省略编号查最近一次 Agent 任务。", "task_id", false},
    {XZ_CANCEL_AGENT, "仅在用户明确要求停止时取消指定 ESP-Claw Agent 任务。先查询编号，已执行的操作无法撤回。", "task_id", true},
    {XZ_GET_LUA, "收到设备提示 " XZ_LUA_HINT " N 时用 task_id=N 查询并按结果播报。省略编号查最近一次 Lua 后台任务。", "task_id", false},
    {XZ_CANCEL_LUA, "仅在用户明确要求停止时按 task_id 取消后台 Lua 任务。已执行的操作无法撤回。", "task_id", true},
};

bool xz_builtin_name(const char *name, size_t length)
{
    if (length == strlen(XZ_RUN_LUA) && !strncmp(name, XZ_RUN_LUA, length)) {
        return true;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (length == strlen(commands[i].name) && !strncmp(name, commands[i].name, length)) {
            return true;
        }
    }
    return false;
}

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

static bool add_name(cJSON *list, const char *name)
{
    cJSON *value = cJSON_CreateString(name);
    if (!cJSON_AddItemToArray(list, value)) {
        cJSON_Delete(value);
        return false;
    }
    return true;
}

static cJSON *tool_schema(cJSON *list, const char *name, const char *description)
{
    cJSON *tool = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(list, tool)) {
        cJSON_Delete(tool);
        return NULL;
    }
    cJSON *schema = cJSON_AddObjectToObject(tool, "inputSchema");
    if (!cJSON_AddStringToObject(tool, "name", name) || !cJSON_AddStringToObject(tool, "description", description) ||
            !cJSON_AddStringToObject(schema, "type", "object") || !cJSON_AddObjectToObject(schema, "properties")) {
        return NULL;
    }
    return schema;
}

static cJSON *property(cJSON *schema, const char *name, const char *type, const char *description, bool required)
{
    cJSON *prop = cJSON_AddObjectToObject(cJSON_GetObjectItemCaseSensitive(schema, "properties"), name);
    if (!cJSON_AddStringToObject(prop, "type", type) ||
            (description && !cJSON_AddStringToObject(prop, "description", description))) {
        return NULL;
    }
    if (required) {
        cJSON *names = cJSON_GetObjectItemCaseSensitive(schema, "required");
        if (!names) {
            names = cJSON_AddArrayToObject(schema, "required");
        }
        if (!add_name(names, name)) {
            return NULL;
        }
    }
    return prop;
}

static bool describe_script(cJSON *list, const xz_script_t *script)
{
    static const char hint[] = " 耗时较长时返回任务编号。可用 " XZ_LUA_RUN " 立即转后台。";
    char description[sizeof(script->description) + sizeof(hint)];
    snprintf(description, sizeof(description), "%s%s", script->description, script->async ? hint : "");
    cJSON *schema = tool_schema(list, script->name, description);
    if (!schema || (script->strict && !cJSON_AddFalseToObject(schema, "additionalProperties"))) {
        return false;
    }
    for (size_t i = 0; i < script->parameter_count; ++i) {
        const xz_parameter_t *p = &script->fields[i];
        if (!property(schema, p->name, p->type, p->description, p->required)) {
            return false;
        }
    }
    return true;
}

static bool describe_async(cJSON *list)
{
    cJSON *schema = tool_schema(list, XZ_RUN_LUA,
                                "后台运行支持异步的本机工具。按该工具的参数声明传 args。Claw 刚返回的新工具名可立即使用。"
                                "返回 task_id；running 表示已接单，勿重复提交。用 get_lua_result 查询结果。");
    cJSON *selector = property(schema, "script", "string", "脚本注册名", true);
    if (!selector || !cJSON_AddFalseToObject(schema, "additionalProperties") ||
            !property(schema, "args", "object", "按所选脚本的说明填写。没有必填参数时可省略。", false)) {
        return false;
    }
    return true;
}

static bool describe_apps(cJSON *list, const char *name)
{
    cJSON *schema = tool_schema(list, name, "用户要打开本机桌面上的应用或游戏时使用。先 list 按显示名称找到 app_id，再 open 打开。"
                                "有重名时先问用户。busy 表示其他应用正在使用前台。");
    cJSON *action = property(schema, "action", "string", NULL, true);
    cJSON *actions = cJSON_AddArrayToObject(action, "enum");
    return actions && add_name(actions, "list") && add_name(actions, "open") &&
           property(schema, "app_id", "string", "open 必填，使用 list 返回的 ID", false) &&
           property(schema, "cursor", "integer", "仅 list，可传上一页的 next_cursor", false) &&
           cJSON_AddFalseToObject(schema, "additionalProperties");
}

static size_t script_index(claw_xiaozhi_handle_t s, const char *name);

static const char *const lua_methods[] = {XZ_LUA_EXEC, XZ_LUA_RUN, XZ_LUA_JOBS, XZ_LUA_STOP};

bool xz_lua_method(const char *name, size_t length)
{
    for (size_t i = 0; i < sizeof(lua_methods) / sizeof(lua_methods[0]); ++i) {
        if (length == strlen(lua_methods[i]) && !strncmp(name, lua_methods[i], length)) {
            return true;
        }
    }
    return false;
}

static bool describe_lua_methods(claw_xiaozhi_handle_t s, cJSON *list)
{
    for (size_t i = 0; i < sizeof(lua_methods) / sizeof(lua_methods[0]); ++i) {
        const char *name = lua_methods[i];
        if (script_index(s, name) < s->script_count) {
            // An older published script retains its name after a firmware upgrade.
            continue;
        }
        bool exec = !strcmp(name, XZ_LUA_EXEC), run = !strcmp(name, XZ_LUA_RUN), jobs = !strcmp(name, XZ_LUA_JOBS);
        const char *desc = exec ? "执行已注册脚本。支持后台的脚本等待较久会返回 job_id，勿重复提交。仅 args 传入脚本。" :
                           run ? "立即后台运行支持异步的已注册脚本。用 lua_jobs 查询，勿重复提交。" :
                           jobs ? "list 列出保留的 Lua 任务，get 查结果，tail 读日志。get 和 tail 需 job_id。" :
                           "仅在用户要求停止时按 job_id 取消 Lua 任务。";
        cJSON *schema = tool_schema(list, name, desc);
        if (!schema || !cJSON_AddFalseToObject(schema, "additionalProperties")) {
            return false;
        }
        if (exec || run) {
            if (!property(schema, "script", "string", "已注册的工具名", true) ||
                    !property(schema, "args", "object", "按工具声明填写", false) ||
                    !property(schema, "timeout_ms", "integer", "执行时限，仅可缩短", false) ||
                    (exec && !property(schema, "yield_time_ms", "integer", "等待毫秒数，0 等待执行完成", false))) {
                return false;
            }
        } else if (!property(schema, "job_id", "string", "返回的 Lua 作业编号", !jobs)) {
            return false;
        } else if (jobs) {
            cJSON *action = property(schema, "action", "string", NULL, true);
            cJSON *values = cJSON_AddArrayToObject(action, "enum");
            if (!values || !add_name(values, "list") || !add_name(values, "get") || !add_name(values, "tail") ||
                    !property(schema, "since_seq", "string", "日志偏移，十进制", false) ||
                    !property(schema, "max_bytes", "integer", "日志字节数，1..1024", false)) {
                return false;
            }
        }
    }
    return true;
}

static bool describe_native(claw_xiaozhi_handle_t s, cJSON *list, const char *app_tool)
{
    bool ok = true;
    for (size_t i = 0; ok && i < sizeof(commands) / sizeof(commands[0]); ++i) {
        cJSON *schema = tool_schema(list, commands[i].name, commands[i].description);
        const char *type = !strcmp(commands[i].arg, "task_id") ? "integer" : "string";
        cJSON *arg = property(schema, commands[i].arg, type, NULL, commands[i].required);
        ok = arg && cJSON_AddFalseToObject(schema, "additionalProperties");
        if (ok && !strcmp(commands[i].name, XZ_ASK_AGENT)) {
            ok = property(schema, "claw_session_id", "integer", "单次指定目标，省略时发给当前会话", false) != NULL;
        } else if (ok && !strcmp(commands[i].name, XZ_AGENT_SESSIONS)) {
            cJSON *actions = cJSON_AddArrayToObject(arg, "enum");
            ok = actions && add_name(actions, "list") && add_name(actions, "select") && add_name(actions, "create") &&
                 property(schema, "query", "string", "仅 list，可选名称片段", false) &&
                 property(schema, "cursor", "integer", "仅 list，上一页的 next_cursor", false) &&
                 property(schema, "claw_session_id", "integer", "仅 select，必填", false) &&
                 property(schema, "title", "string", "仅 create，省略时由首条消息命名", false);
        }
    }
    return ok && describe_lua_methods(s, list) && describe_async(list) && (!*app_tool || describe_apps(list, app_tool));
}

static int compare_parameters(const void *a, const void *b)
{
    return strcmp(((const xz_parameter_t *)a)->name, ((const xz_parameter_t *)b)->name);
}

static size_t script_index(claw_xiaozhi_handle_t s, const char *name)
{
    size_t i = 0;
    while (i < s->script_count && strcmp(s->scripts[i]->name, name)) {
        ++i;
    }
    return i;
}

esp_err_t xz_init_app_tool(claw_xiaozhi_handle_t s)
{
    // A previously published tool owns its name across upgrades. Pick the first free native name.
    strlcpy(s->app_tool_name, XZ_DESKTOP_APPS, sizeof(s->app_tool_name));
    for (unsigned suffix = 2; script_index(s, s->app_tool_name) < s->script_count; ++suffix) {
        snprintf(s->app_tool_name, sizeof(s->app_tool_name), XZ_DESKTOP_APPS "_%u", suffix);
    }
    return ESP_OK;
}

static bool parse_cursor(claw_xiaozhi_handle_t s, const char *token, size_t *index)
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

static esp_err_t add_cursor(claw_xiaozhi_handle_t s, cJSON *result, const char *key, size_t index)
{
    char token[48];
    snprintf(token, sizeof(token), "%" PRIu32 "-%zu", s->catalogue_generation, index);
    return cJSON_AddStringToObject(result, key, token) ? ESP_OK : ESP_ERR_NO_MEM;
}

// Offsets are valid only within the advertised catalogue generation.
static esp_err_t tool_page(claw_xiaozhi_handle_t s, const cJSON *cursor, cJSON *result)
{
    cJSON *list = cJSON_AddArrayToObject(result, "tools");
    if (!list) {
        return ESP_ERR_NO_MEM;
    }
    size_t index = 0, bytes = 2; // Opening and closing array brackets.
    bool nonempty = false;
    if (cursor && !cJSON_IsString(cursor)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cursor && cursor->valuestring[0]) {
        if (s->apps && !strcmp(cursor->valuestring, "desktop")) {
            return describe_apps(list, s->app_tool_name) ? ESP_OK : ESP_ERR_NO_MEM;
        }
        if (!parse_cursor(s, cursor->valuestring, &index)) {
            return ESP_ERR_INVALID_ARG;
        }
    } else {
        if (!describe_native(s, list, s->app_tool_name)) {
            return ESP_ERR_NO_MEM;
        }
        char *native = cJSON_PrintUnformatted(list);
        if (!native) {
            return ESP_ERR_NO_MEM;
        }
        bytes = strlen(native);
        cJSON_free(native);
        if (bytes > XZ_CATALOGUE_BYTES) {
            return XZ_ERR_TOOL_TOO_LARGE;
        }
        nonempty = true;
    }
    while (index < s->script_count) {
        const xz_script_t *script = s->scripts[index];
        size_t added = script->schema_bytes + nonempty;
        if (added > XZ_CATALOGUE_BYTES - bytes) {
            return add_cursor(s, result, "nextCursor", index);
        }
        if (!describe_script(list, script)) {
            return ESP_ERR_NO_MEM;
        }
        bytes += added;
        nonempty = true;
        ++index;
    }
    return ESP_OK;
}

esp_err_t xz_add_tool_list(claw_xiaozhi_handle_t s, const cJSON *cursor, cJSON *result)
{
    xSemaphoreTake(s->script_writer, portMAX_DELAY);
    esp_err_t err = tool_page(s, cursor, result);
    xSemaphoreGive(s->script_writer);
    return err;
}

xz_script_t *xz_script_acquire(claw_xiaozhi_handle_t s, const char *name)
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

// Snapshot the record and its declarations together before releasing the writer.
esp_err_t xz_script_open(claw_xiaozhi_handle_t s, const char *name, xz_script_t **script, char **source)
{
    *source = NULL;
    *script = NULL;
    if (!name || xz_builtin_name(name, strlen(name)) || !strcmp(name, s->app_tool_name)) {
        return ESP_OK;
    }
    xSemaphoreTake(s->script_writer, portMAX_DELAY);
    *script = xz_script_acquire(s, name);
    esp_err_t err = *script && (*script)->revision ? xz_store_read(s, *script, source) : ESP_OK;
    xSemaphoreGive(s->script_writer);
    return err;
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
    if (!name || !identifier(name) || xz_builtin_name(name, strlen(name)) || !desc || !*desc ||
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
    cJSON *list = cJSON_CreateArray();
    char *json = list && describe_script(list, script) ? cJSON_PrintUnformatted(list) : NULL;
    cJSON_Delete(list);
    if (!json) {
        return ESP_ERR_NO_MEM;
    }
    script->schema_bytes = strlen(json) - 2;
    cJSON_free(json);
    return script->schema_bytes + 2 <= XZ_CATALOGUE_BYTES ? ESP_OK : XZ_ERR_TOOL_TOO_LARGE;
}

static size_t index_bytes(const xz_script_t *script)
{
    return sizeof(*script) + script->parameter_count * sizeof(xz_parameter_t) + (script->path ? strlen(script->path) + 1 : 0);
}

// All mutations hold script_writer. Readers of the pointer array also hold the voice mutex.
static esp_err_t reserve_script(claw_xiaozhi_handle_t s, size_t count, size_t metadata)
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

static void catalogue_changed_locked(claw_xiaozhi_handle_t s)
{
    ++s->catalogue_generation;
    if (s->status.mqtt_connected) {
        s->refresh_tools = true;
        xSemaphoreGive(s->wake);
    }
}

static esp_err_t install_script(claw_xiaozhi_handle_t s, xz_script_t *script, bool restoring, const char *source, uint32_t *revision)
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
    if (!script->revision && (s->running || s->draining)) {
        xSemaphoreGive(s->mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (!same_schema) {
        catalogue_changed_locked(s);
    }
    atomic_fetch_add(&script->refs, 1);
    s->scripts[i] = script;
    s->script_count += !old;
    s->script_bytes = metadata;
    xSemaphoreGive(s->mutex);
    xz_script_release(old);
    if (revision) {
        *revision = script->revision;
    }
    return ESP_OK;
}

typedef struct {
    size_t slot, offset, bytes;
    uint32_t revision;
} stored_record_t;

static esp_err_t register_script(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *path,
                                 const char *source, uint32_t ms, const xz_parameters_t *params,
                                 const stored_record_t *stored, uint32_t *revision)
{
    if (!s || (name && !strcmp(name, s->app_tool_name)) || (source && strlen(source) > s->max_script_bytes)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (name && !stored && xz_lua_method(name, strlen(name))) {
        return ESP_ERR_INVALID_ARG;
    }
    xz_script_t *script = NULL;
    esp_err_t err = make_script(name, desc, path, source || stored, ms, params, &script);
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

esp_err_t xz_init_status_tool(claw_xiaozhi_handle_t s, const char *path)
{
    static const xz_parameters_t status_params = {
        .async = true, .count = 1,
        .fields = {{.name = "include_memory", .type = "boolean", .description = "设为 true 时附带内存使用情况，默认 false。"}}
    };
    return register_script(s, XZ_STATUS_TOOL, "读取本机芯片、固件、重启原因和运行时间。", path, NULL,
                           XZ_STATUS_TIMEOUT_MS, &status_params, NULL, NULL);
}

esp_err_t xz_script_publish(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *source,
                            uint32_t ms, const xz_parameters_t *params, uint32_t *revision)
{
    if (!source || !revision) {
        return ESP_ERR_INVALID_ARG;
    }
    return register_script(s, name, desc, NULL, source, ms, params, NULL, revision);
}

esp_err_t xz_script_restore(claw_xiaozhi_handle_t s, const char *name, const char *desc, size_t offset, size_t bytes,
                            uint32_t ms, const xz_parameters_t *params, size_t slot, uint32_t revision)
{
    const stored_record_t stored = {.slot = slot, .offset = offset, .bytes = bytes, .revision = revision};
    return register_script(s, name, desc, NULL, NULL, ms, params, &stored, NULL);
}

esp_err_t xz_script_unpublish(claw_xiaozhi_handle_t s, const char *name)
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
            catalogue_changed_locked(s);
            xSemaphoreGive(s->mutex);
            xz_script_release(script);
        }
    }
    xSemaphoreGive(s->script_writer);
    return err;
}

#define XZ_MANAGEMENT_PAGE_SIZE 6

esp_err_t xz_script_list(claw_xiaozhi_handle_t s, const char *cursor, cJSON *result)
{
    cJSON *list = cJSON_AddArrayToObject(result, "scripts");
    if (!list) {
        return ESP_ERR_NO_MEM;
    }
    size_t i = 0, count = 0;
    xSemaphoreTake(s->script_writer, portMAX_DELAY);
    esp_err_t err = cursor && !parse_cursor(s, cursor, &i) ? ESP_ERR_INVALID_ARG : ESP_OK;
    for (; err == ESP_OK && i < s->script_count; ++i) {
        const xz_script_t *script = s->scripts[i];
        if (!script->revision) {
            continue;
        }
        if (count == XZ_MANAGEMENT_PAGE_SIZE) {
            err = add_cursor(s, result, "next_cursor", i);
            break;
        }
        cJSON *item = cJSON_CreateObject();
        if (!cJSON_AddItemToArray(list, item)) {
            cJSON_Delete(item);
            err = ESP_ERR_NO_MEM;
        } else if (!cJSON_AddStringToObject(item, "name", script->name) ||
                   !cJSON_AddStringToObject(item, "description", script->description) ||
                   !cJSON_AddNumberToObject(item, "revision", script->revision) ||
                   !cJSON_AddBoolToObject(item, "async", script->async)) {
            err = ESP_ERR_NO_MEM;
        }
        ++count;
    }
    xSemaphoreGive(s->script_writer);
    return err;
}

void xz_scripts_free(claw_xiaozhi_handle_t s)
{
    for (size_t i = 0; i < s->script_count; ++i) {
        xz_script_release(s->scripts[i]);
    }
    free(s->scripts);
    free(s->script_store_dir);
    if (s->script_writer) {
        vSemaphoreDelete(s->script_writer);
    }
}
