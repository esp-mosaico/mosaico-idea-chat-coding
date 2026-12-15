/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Allow for two fully escaped IDs and the JSON-RPC envelope including modern serverInfo.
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
    {XZ_CANCEL_AGENT, "仅在用户明确要求停止时取消指定 ESP-Claw Agent 任务。先查编号。cancelling 仍在等待确认，unknown 表示结果未确认。已执行的操作无法撤回。", "task_id", true},
};

bool xz_builtin_name(const char *name, size_t length)
{
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (length == strlen(commands[i].name) && !strncmp(name, commands[i].name, length)) {
            return true;
        }
    }
    return false;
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
    static const char hint[] = " 支持后台运行，耗时较长时返回 job_id。";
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

static bool describe_apps(cJSON *list, const char *name)
{
    cJSON *schema = tool_schema(list, name, "操作本机桌面应用。先 list 按名称找 app_id，重名先询问。open 启动，started 仅表示已受理，"
                                "status 查状态。describe 查看允许的命令和参数，再 invoke 调用并按真实回复播报。"
                                "busy 不抢占前台。close 仅在用户要求退出时使用。超时勿重复执行。有 command_id 时用 command_result 查迟到回复。");
    cJSON *action = property(schema, "action", "string", NULL, true);
    cJSON *actions = cJSON_AddArrayToObject(action, "enum");
    return actions && add_name(actions, "list") && add_name(actions, "open") &&
           add_name(actions, "describe") && add_name(actions, "status") && add_name(actions, "invoke") && add_name(actions, "command_result") && add_name(actions, "close") &&
           property(schema, "app_id", "string", "除 list 外必填，使用 list 返回的 ID", false) &&
           property(schema, "wait_ready", "boolean", "仅 open，可等待应用报告 ready", false) &&
           property(schema, "command_id", "string", "仅 command_result，使用原调用的命令编号", false) &&
           property(schema, "command", "string", "仅 invoke，使用 describe 返回的命令名", false) &&
           property(schema, "payload", "object", "仅 invoke，按命令声明填写参数", false) &&
           property(schema, "cursor", "integer", "仅 list，可传上一页的 next_cursor", false) &&
           cJSON_AddFalseToObject(schema, "additionalProperties");
}

static const char *const lua_methods[XZ_METHOD_COUNT] = {
    [XZ_EXEC] = XZ_LUA_EXEC, [XZ_RUN] = XZ_LUA_RUN, [XZ_JOBS] = XZ_LUA_JOBS, [XZ_STOP] = XZ_LUA_STOP
};

bool xz_lua_method(claw_xiaozhi_handle_t s, const char *name, size_t length)
{
    for (size_t i = 0; i < XZ_METHOD_COUNT; ++i) {
        if ((length == strlen(lua_methods[i]) && !strncmp(name, lua_methods[i], length)) ||
                (length == strlen(s->methods[i]) && !strncmp(name, s->methods[i], length))) {
            return true;
        }
    }
    return false;
}

static bool describe_lua_methods(claw_xiaozhi_handle_t s, cJSON *list)
{
    for (size_t i = 0; i < XZ_METHOD_COUNT; ++i) {
        const char *name = s->methods[i];
        bool exec = i == XZ_EXEC, run = i == XZ_RUN, jobs = i == XZ_JOBS;
        const char *desc = exec ? "执行已注册脚本。支持后台的脚本等待较久会返回 job_id，勿重复提交。仅 args 传入脚本。" :
                           run ? "立即后台运行支持异步的已注册脚本。用 job_id 查询，勿重复提交。" :
                           jobs ? "收到 " XZ_LUA_HINT " ID 时用 get 和该 job_id 查询结果。list 列任务，tail 读取指定 job_id 的日志。" :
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
    return ok && describe_lua_methods(s, list) && (!*app_tool || describe_apps(list, app_tool));
}

static bool is_registered(xz_scripts_t registry, const char *name)
{
    xz_script_t *script = xz_script_acquire(registry, name);
    if (!script) {
        return false;
    }
    xz_script_release(script);
    return true;
}

// Restored scripts keep their original names. Freeze the free native names
// before exposing discovery, publication receipts or completion hints.
static void native_name(claw_xiaozhi_handle_t s, const char *base, char *out)
{
    strlcpy(out, base, XZ_TOOL_NAME);
    for (unsigned suffix = 2; is_registered(s->published, out); ++suffix) {
        snprintf(out, XZ_TOOL_NAME, "%s_%u", base, suffix);
    }
}

static void init_tool_names(claw_xiaozhi_handle_t s)
{
    for (size_t i = 0; i < XZ_METHOD_COUNT; ++i) {
        native_name(s, lua_methods[i], s->methods[i]);
    }
    if (s->desktop) {
        native_name(s, XZ_DESKTOP_APPS, s->app_tool_name);
    }
}

static bool reserved(void *ctx, const char *name, bool restoring)
{
    claw_xiaozhi_handle_t s = ctx;
    return xz_builtin_name(name, strlen(name)) ||
           (!restoring && (!strcmp(name, s->app_tool_name) || xz_lua_method(s, name, strlen(name))));
}

static esp_err_t measure_schema(const xz_script_t *script, size_t *bytes)
{
    cJSON *list = cJSON_CreateArray();
    char *json = list && describe_script(list, script) ? cJSON_PrintUnformatted(list) : NULL;
    cJSON_Delete(list);
    if (!json) {
        return ESP_ERR_NO_MEM;
    }
    *bytes = strlen(json) - 2;
    cJSON_free(json);
    return *bytes + 2 <= XZ_CATALOGUE_BYTES ? ESP_OK : XZ_ERR_TOOL_TOO_LARGE;
}

static void catalogue_changed(void *ctx)
{
    claw_xiaozhi_handle_t s = ctx;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->status.mqtt_connected) {
        s->refresh_tools = true;
        xSemaphoreGive(s->wake);
    }
    xSemaphoreGive(s->mutex);
}

esp_err_t xz_init_scripts(claw_xiaozhi_handle_t s, const claw_xiaozhi_config_t *cfg)
{
    const xz_script_config_t config = {
        .directory = cfg->script_store_dir, .max_bytes = cfg->max_script_bytes,
        .builtin_path = cfg->status_script, .ctx = s,
        .reserved = reserved, .measure = measure_schema, .changed = catalogue_changed
    };
    esp_err_t err = xz_scripts_create(&config, &s->published);
    if (err == ESP_OK) {
        init_tool_names(s);
    }
    return err;
}

typedef struct {
    cJSON *list;
    size_t bytes;
    bool nonempty;
} tool_page_t;

static esp_err_t append_script(void *ctx, const xz_script_t *script)
{
    tool_page_t *page = ctx;
    size_t added = script->schema_bytes + page->nonempty;
    if (added > XZ_CATALOGUE_BYTES - page->bytes) {
        return ESP_ERR_NOT_FINISHED;
    }
    if (!describe_script(page->list, script)) {
        return ESP_ERR_NO_MEM;
    }
    page->bytes += added;
    page->nonempty = true;
    return ESP_OK;
}

// Offsets are valid only within the advertised catalogue generation.
esp_err_t xz_add_tool_list(claw_xiaozhi_handle_t s, const cJSON *cursor, cJSON *result)
{
    cJSON *list = cJSON_AddArrayToObject(result, "tools");
    if (!list) {
        return ESP_ERR_NO_MEM;
    }
    size_t bytes = 2; // Opening and closing array brackets.
    bool nonempty = false;
    if (cursor && !cJSON_IsString(cursor)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cursor && cursor->valuestring[0]) {
        if (s->desktop && !strcmp(cursor->valuestring, "desktop")) {
            return describe_apps(list, s->app_tool_name) ? ESP_OK : ESP_ERR_NO_MEM;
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
    tool_page_t page = {.list = list, .bytes = bytes, .nonempty = nonempty};
    const char *token = cursor && cursor->valuestring[0] ? cursor->valuestring : NULL;
    return xz_scripts_page(s->published, token, result, "nextCursor", append_script, &page);
}
