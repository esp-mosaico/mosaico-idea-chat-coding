/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"

// Allow for two fully escaped IDs and the JSON-RPC envelope including modern serverInfo.
#define XZ_CATALOGUE_BYTES (XZ_WIRE_LIMIT - 6 * (XZ_RPC_ID_BYTES + XZ_SESSION_BYTES) - 512)

static const struct {
    const char *name, *description, *arg;
    bool required;
} commands[] = {
    {
        XZ_ASK_AGENT, "需要本机 Claw 时发送任务或追问。默认沿用当前会话，首次自动创建。指定 claw_session_id 仅作用于本轮。"
        "done 只结束本轮。若 Claw 提问，转述给用户，再用原会话 ID 发送回答。running 时等设备提示或用户追问再查，勿重发。", "text", true
    },
    {
        XZ_AGENT_SESSIONS, "list 按名称查本机 Claw 会话，可用 next_cursor 翻页。用名称与用户沟通，同名或不明确时先询问。"
        "仅在用户要求时 select 切换默认会话或 create 新建并选中，均不发送消息。", "action", true
    },
    {XZ_GET_AGENT, "收到设备提示 " XZ_AGENT_HINT " N 时，必须用 task_id=N 查询并按实际状态和结果播报。用户可随时查询，省略编号查最近一次 Agent 任务。", "task_id", false},
    {XZ_CANCEL_AGENT, "仅在用户明确要求停止时取消指定 ESP-Claw Agent 任务。先查询编号，已执行的操作无法撤回。", "task_id", true},
    {XZ_GET_LUA, "查询 run_lua_async 的进度或结果。省略 task_id 查询最近一次 Lua 任务，重连后也可查询。", "task_id", false},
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

bool xz_script_accepts(const xz_script_t *script, const cJSON *args)
{
    if (args && !cJSON_IsObject(args)) {
        return false;
    }
    if (!script->strict) {
        return true;
    }
    int present = 0;
    for (size_t i = 0; i < script->parameters.count; ++i) {
        const xz_parameter_t *p = &script->parameters.fields[i];
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, p->name);
        if ((!v && p->required) || !matches(p->type, v)) {
            return false;
        }
        present += v != NULL;
    }
    // Count all members to reject both duplicate and undeclared keys.
    return present == cJSON_GetArraySize(args);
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
    static const char hint[] = " 本调用等待结果。需后台执行时用 " XZ_RUN_LUA "。";
    char description[sizeof(script->description) + sizeof(hint)];
    snprintf(description, sizeof(description), "%s%s", script->description, script->parameters.async ? hint : "");
    cJSON *schema = tool_schema(list, script->name, description);
    if (!schema || (script->strict && !cJSON_AddFalseToObject(schema, "additionalProperties"))) {
        return false;
    }
    for (size_t i = 0; i < script->parameters.count; ++i) {
        const xz_parameter_t *p = &script->parameters.fields[i];
        if (!property(schema, p->name, p->type, p->description, p->required)) {
            return false;
        }
    }
    return true;
}

static bool describe_async(cJSON *list, xz_script_t *const *scripts, size_t count)
{
    static const char intro[] = "后台运行已发布的本机 Lua 脚本。可立即使用 Claw 刚返回的新注册名及参数，即使下表尚未刷新。"
                                "立即返回 task_id。running 表示已接单，勿重复提交。用户询问时用 get_lua_result 查询。";
    size_t size = sizeof(intro);
    for (size_t i = 0; i < count; ++i) {
        const xz_script_t *s = scripts[i];
        if (s->parameters.async) {
            size += sizeof(s->name) + sizeof(s->description) + sizeof("\n （无参数）") +
                    s->parameters.count * (sizeof(xz_parameter_t) + sizeof("\n  (, 必填) "));
        }
    }
    char *description = malloc(size);
    if (!description) {
        return false;
    }
    size_t used = strlcpy(description, intro, size);
    for (size_t i = 0; i < count; ++i) {
        const xz_script_t *s = scripts[i];
        if (!s->parameters.async) {
            continue;
        }
        int n = snprintf(description + used, size - used, "\n%s %s%s", s->name, s->description,
                         s->parameters.count ? "" : "（无参数）");
        if (n < 0 || (size_t)n >= size - used) {
            free(description);
            return false;
        }
        used += n;
        for (size_t j = 0; j < s->parameters.count; ++j) {
            const xz_parameter_t *p = &s->parameters.fields[j];
            n = snprintf(description + used, size - used, "\n  %s (%s, %s) %s", p->name, p->type,
                         p->required ? "必填" : "可选", p->description);
            if (n < 0 || (size_t)n >= size - used) {
                free(description);
                return false;
            }
            used += n;
        }
    }
    cJSON *schema = tool_schema(list, XZ_RUN_LUA, description);
    free(description);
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

static char *catalogue(xz_script_t *const *scripts, size_t count, const char *app_tool, bool *next_page)
{
    cJSON *list = cJSON_CreateArray();
    bool ok = list != NULL;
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
    for (size_t i = 0; ok && i < count; ++i) {
        ok = describe_script(list, scripts[i]);
    }
    ok = ok && describe_async(list, scripts, count) && (!*app_tool || describe_apps(list, app_tool));
    char *json = ok ? cJSON_PrintUnformatted(list) : NULL;
    *next_page = json && *app_tool && strlen(json) > XZ_CATALOGUE_BYTES;
    if (*next_page) {
        // A firmware upgrade must still fit every previously valid script catalogue on the wire.
        cJSON_free(json);
        cJSON_DeleteItemFromArray(list, cJSON_GetArraySize(list) - 1);
        json = cJSON_PrintUnformatted(list);
    }
    cJSON_Delete(list);
    return json;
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
    char *json = catalogue(s->scripts, s->script_count, s->app_tool_name, &s->app_tool_next_page);
    if (!json) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_free(s->tools_json);
    s->tools_json = json;
    return ESP_OK;
}

esp_err_t xz_add_tool_list(claw_xiaozhi_handle_t s, const cJSON *cursor, cJSON *result)
{
    static const char page[] = "desktop";
    if (cursor && !(cJSON_IsString(cursor) && !cursor->valuestring[0])) {
        if (!s->apps || !cJSON_IsString(cursor) || strcmp(cursor->valuestring, page)) {
            return ESP_ERR_INVALID_ARG;
        }
        cJSON *list = cJSON_AddArrayToObject(result, "tools");
        return list && describe_apps(list, s->app_tool_name) ? ESP_OK : ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    bool ok = cJSON_AddRawToObject(result, "tools", s->tools_json) &&
              (!s->app_tool_next_page || cJSON_AddStringToObject(result, "nextCursor", page));
    xSemaphoreGive(s->mutex);
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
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

void xz_script_release(xz_script_t *script)
{
    if (script && atomic_fetch_sub(&script->refs, 1) == 1) {
        free(script->source);
        free(script);
    }
}

static esp_err_t make_script(const char *name, const char *desc, const char *path, const char *source,
                             uint32_t ms, const xz_parameters_t *params, xz_script_t **out)
{
    if (!name || !identifier(name) || xz_builtin_name(name, strlen(name)) || !desc || !*desc ||
            (!source && (!path || *path != '/')) || (source && !strcmp(name, XZ_STATUS_TOOL)) ||
            !ms || ms > XZ_TOOL_MAX_TIMEOUT_MS || (params && params->count > XZ_PARAM_LIMIT)) {
        return ESP_ERR_INVALID_ARG;
    }
    xz_script_t *script = calloc(1, sizeof(*script));
    if (!script) {
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&script->refs, 1);
    *out = script;
    if (strlcpy(script->name, name, sizeof(script->name)) >= sizeof(script->name) ||
            strlcpy(script->description, desc, sizeof(script->description)) >= sizeof(script->description) ||
            (path && strlcpy(script->path, path, sizeof(script->path)) >= sizeof(script->path))) {
        return ESP_ERR_INVALID_ARG;
    }
    script->timeout_ms = ms;
    script->strict = params || source;
    if (params) {
        script->parameters = *params;
        xz_parameter_t *fields = script->parameters.fields;
        qsort(fields, params->count, sizeof(*fields), compare_parameters);
        for (size_t i = 0; i < params->count; ++i) {
            if (!identifier(fields[i].name) || !matches(fields[i].type, NULL) || !*fields[i].description ||
                    (i && !strcmp(fields[i - 1].name, fields[i].name))) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }
    if (source) {
        size_t size = strlen(source) + 1;
        script->source = heap_caps_calloc_prefer(1, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
        if (!script->source) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(script->source, source, size);
    }
    return ESP_OK;
}

// Only the writer changes slots. Disk I/O never holds the voice mutex.
static size_t free_store_slot(claw_xiaozhi_handle_t s)
{
    bool used[XZ_TOOL_LIMIT] = {0};
    for (size_t i = 0; i < s->script_count; ++i) {
        if (s->scripts[i]->source) {
            used[s->scripts[i]->slot] = true;
        }
    }
    size_t slot = 0;
    while (slot < XZ_TOOL_LIMIT && used[slot]) {
        ++slot;
    }
    return slot;
}

static esp_err_t install_script(claw_xiaozhi_handle_t s, xz_script_t *script, bool restoring, uint32_t *revision)
{
    size_t i = script_index(s, script->name);
    if (i == XZ_TOOL_LIMIT) {
        return ESP_ERR_NO_MEM;
    }
    xz_script_t *old = i < s->script_count ? s->scripts[i] : NULL;
    if (old && (restoring || (!!old->source != !!script->source))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (revision) {
        if (old && !strcmp(old->description, script->description) && old->timeout_ms == script->timeout_ms &&
                !memcmp(&old->parameters, &script->parameters, sizeof(old->parameters)) && !strcmp(old->source, script->source)) {
            *revision = old->revision;
            return ESP_OK;
        }
        if (old && old->revision == INT32_MAX) {
            return ESP_ERR_INVALID_STATE;
        }
        script->revision = old ? old->revision + 1 : 1;
        script->slot = old ? old->slot : free_store_slot(s);
    }
    xz_script_t *next[XZ_TOOL_LIMIT];
    memcpy(next, s->scripts, sizeof(next));
    next[i] = script;
    size_t count = s->script_count + !old;
    bool next_page;
    char *json = catalogue(next, count, s->app_tool_name, &next_page);
    if (!json) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = strlen(json) > XZ_CATALOGUE_BYTES ? ESP_ERR_INVALID_SIZE : ESP_OK;
    if (err == ESP_OK && revision) {
        err = xz_store_save(s, script);
    }
    if (err == ESP_OK) {
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        if (!script->source && (s->running || s->draining)) {
            err = ESP_ERR_INVALID_STATE;
        } else {
            if (!s->tools_json || strcmp(s->tools_json, json)) {
                ++s->catalogue_generation;
                if (s->status.mqtt_connected) {
                    s->refresh_tools = true;
                    xSemaphoreGive(s->wake);
                }
            }
            cJSON_free(s->tools_json);
            s->tools_json = json;
            s->app_tool_next_page = next_page;
            json = NULL;
            atomic_fetch_add(&script->refs, 1);
            s->scripts[i] = script;
            s->script_count = count;
        }
        xSemaphoreGive(s->mutex);
        if (err == ESP_OK) {
            xz_script_release(old);
            if (revision) {
                *revision = script->revision;
            }
        }
    }
    cJSON_free(json);
    return err;
}

static esp_err_t register_script(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *path,
                                 const char *source, uint32_t ms, const xz_parameters_t *params,
                                 size_t slot, uint32_t stored_revision, uint32_t *revision)
{
    if (!s || (name && !strcmp(name, s->app_tool_name)) || (source && strlen(source) > s->max_script_bytes)) {
        return ESP_ERR_INVALID_ARG;
    }
    xz_script_t *script = NULL;
    esp_err_t err = make_script(name, desc, path, source, ms, params, &script);
    if (err == ESP_OK) {
        script->slot = slot;
        script->revision = stored_revision;
        xSemaphoreTake(s->script_writer, portMAX_DELAY);
        err = install_script(s, script, stored_revision != 0, revision);
        xSemaphoreGive(s->script_writer);
    }
    xz_script_release(script);
    return err;
}

esp_err_t xz_script_register(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *path,
                             uint32_t ms, const xz_parameters_t *params)
{
    return register_script(s, name, desc, path, NULL, ms, params, 0, 0, NULL);
}

esp_err_t xz_script_publish(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *source,
                            uint32_t ms, const xz_parameters_t *params, uint32_t *revision)
{
    if (!source || !revision) {
        return ESP_ERR_INVALID_ARG;
    }
    return register_script(s, name, desc, NULL, source, ms, params, 0, 0, revision);
}

esp_err_t xz_script_restore(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *source,
                            uint32_t ms, const xz_parameters_t *params, size_t slot, uint32_t revision)
{
    return register_script(s, name, desc, NULL, source, ms, params, slot, revision, NULL);
}

esp_err_t claw_xiaozhi_register_script(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *path, uint32_t ms)
{
    return xz_script_register(s, name, desc, path, ms, NULL);
}

void xz_scripts_free(claw_xiaozhi_handle_t s)
{
    for (size_t i = 0; i < s->script_count; ++i) {
        xz_script_release(s->scripts[i]);
    }
    cJSON_free(s->tools_json);
    free(s->script_store_dir);
    if (s->script_writer) {
        vSemaphoreDelete(s->script_writer);
    }
}
