/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"
#include "esp_app_desc.h"

#define XZ_JOB_POLL_US 100000
#define XZ_RPC_ID_BYTES 128
#define XZ_LEGACY_VERSION "2024-11-05"
#define XZ_MODERN_VERSION "2026-07-28"

struct xz_tools {
    claw_xiaozhi_handle_t owner;
    cJSON *id;
    char rpc_session[XZ_SESSION_BYTES];
    claw_execution_context_t ctx;
    char chat[28], correlation[48];
    uint32_t sequence, agent_task, turn;
    claw_lua_job_id_t job;
    int64_t next_poll;
    bool lua_pending, modern_result;
    SemaphoreHandle_t lua_finished;
    xz_agent_result_t result;
};

esp_err_t xz_tools_open(claw_xiaozhi_handle_t owner, xz_tools_t *out)
{
    xz_tools_t t = calloc(1, sizeof(*t));
    if (!t) {
        return ESP_ERR_NO_MEM;
    }
    t->lua_finished = xSemaphoreCreateBinary();
    if (!t->lua_finished) {
        free(t);
        return ESP_ERR_NO_MEM;
    }
    t->owner = owner;
    snprintf(t->chat, sizeof(t->chat), "voice-%" PRIu32, owner->status.generation);
    t->ctx = (claw_execution_context_t) {
        .source = CLAW_EXECUTION_MCP, .session_id = owner->status.generation,
        .principal = "xiaozhi", .channel = "xiaozhi", .chat_id = t->chat, .correlation_id = t->correlation,
        .tool_call_id = t->correlation
    };
    *out = t;
    return ESP_OK;
}

static void lua_complete(const char *job, claw_lua_job_status_t status, void *ctx)
{
    (void)job;
    (void)status;
    xSemaphoreGive((SemaphoreHandle_t)ctx);
}

static bool lua_has_exited(xz_tools_t t, TickType_t wait)
{
    if (t->lua_pending && xSemaphoreTake(t->lua_finished, wait) == pdTRUE) {
        t->lua_pending = false;
    }
    return !t->lua_pending;
}

static void finish(xz_tools_t t, bool cancel, const char *phase)
{
    if (t->turn) {
        xz_chat_complete(t->owner, t->turn, phase);
        t->turn = 0;
    }
    if (t->job[0] && cancel) {
        (void)claw_lua_runtime_cancel(t->owner->lua, t->job, &t->ctx);
    }
    t->agent_task = 0;
    if (lua_has_exited(t, 0)) {
        t->job[0] = 0;
    }
    cJSON_Delete(t->id);
    t->id = NULL;
}

static void release_call(xz_tools_t t)
{
    // The peer stopped waiting for this RPC. An accepted Agent job outlives it.
    if (t->agent_task) {
        xz_agent_detach(t->owner, t->agent_task);
    }
    finish(t, true, t->agent_task ? "background" : "cancelled");
}

void xz_tools_close(xz_tools_t t)
{
    if (t) {
        release_call(t);
        // The owner stays live after a timed-out stop until the VM has actually exited.
        (void)lua_has_exited(t, portMAX_DELAY);
        vSemaphoreDelete(t->lua_finished);
        free(t);
    }
}

static cJSON *response_id(const cJSON *id)
{
    if (cJSON_IsNumber(id)) {
        // cJSON's floating-point formatter can round an adjacent, valid JSON-RPC integer ID.
        char decimal[sizeof("-9007199254740991")];
        snprintf(decimal, sizeof(decimal), "%" PRId64, (int64_t)id->valuedouble);
        return cJSON_CreateRaw(decimal);
    }
    return id ? cJSON_Duplicate(id, true) : cJSON_CreateNull();
}

static esp_err_t send_rpc(xz_transport_t net, const char *session, const cJSON *id, bool error, cJSON *value)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *rpc = cJSON_AddObjectToObject(root, "payload");
    cJSON *copy = response_id(id);
    bool ok = value && cJSON_AddStringToObject(root, "session_id", session) && cJSON_AddStringToObject(root, "type", "mcp") &&
              cJSON_AddStringToObject(rpc, "jsonrpc", "2.0") && cJSON_AddItemToObject(rpc, "id", copy);
    if (!ok) {
        cJSON_Delete(copy);
    }
    if (!(ok && cJSON_AddItemToObject(rpc, error ? "error" : "result", value))) {
        cJSON_Delete(value);
        ok = false;
    }
    esp_err_t err = ok ? xz_transport_json(net, root) : ESP_ERR_NO_MEM;
    cJSON_Delete(root);
    return err;
}

static esp_err_t rpc_error(xz_transport_t net, const char *session, const cJSON *id, int number, const char *message)
{
    cJSON *error = cJSON_CreateObject();
    if (!cJSON_AddNumberToObject(error, "code", number) || !cJSON_AddStringToObject(error, "message", message)) {
        cJSON_Delete(error); return ESP_ERR_NO_MEM;
    }
    return send_rpc(net, session, id, true, error);
}

static esp_err_t send_result(xz_transport_t net, const char *session, const cJSON *id, bool modern, cJSON *result)
{
    if (modern) {
        cJSON *meta = cJSON_AddObjectToObject(result, "_meta");
        cJSON *info = cJSON_AddObjectToObject(meta, "io.modelcontextprotocol/serverInfo");
        if (!cJSON_AddStringToObject(result, "resultType", "complete") || !cJSON_AddStringToObject(info, "name", "esp-claw") ||
                !cJSON_AddStringToObject(info, "version", esp_app_get_description()->version)) {
            cJSON_Delete(result);
            return ESP_ERR_NO_MEM;
        }
    }
    return send_rpc(net, session, id, false, result);
}

static esp_err_t tool_result(xz_transport_t net, const char *session, const cJSON *id, bool modern, bool failed, const char *text)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *content = cJSON_AddArrayToObject(result, "content");
    cJSON *item = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(content, item)) {
        cJSON_Delete(item); cJSON_Delete(result); return ESP_ERR_NO_MEM;
    }
    if (!cJSON_AddStringToObject(item, "type", "text") || !cJSON_AddStringToObject(item, "text", text) ||
            !cJSON_AddBoolToObject(result, "isError", failed)) {
        cJSON_Delete(result); return ESP_ERR_NO_MEM;
    }
    return send_result(net, session, id, modern, result);
}

static bool describe(cJSON *list, const char *name, const char *description, const char *arg, bool required)
{
    cJSON *tool = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(list, tool)) {
        cJSON_Delete(tool);
        return false;
    }
    cJSON *schema = cJSON_AddObjectToObject(tool, "inputSchema");
    cJSON *properties = cJSON_AddObjectToObject(schema, "properties");
    if (!properties || !cJSON_AddStringToObject(tool, "name", name) || !cJSON_AddStringToObject(tool, "description", description) ||
            !cJSON_AddStringToObject(schema, "type", "object")) {
        return false;
    }
    if (!arg) {
        return true;
    }
    cJSON *prop = cJSON_AddObjectToObject(properties, arg);
    if (!cJSON_AddStringToObject(prop, "type", !strcmp(arg, "text") ? "string" : "integer")) {
        return false;
    }
    if (required) {
        cJSON *names = cJSON_CreateStringArray(&arg, 1);
        if (!cJSON_AddItemToObject(schema, "required", names)) {
            cJSON_Delete(names);
            return false;
        }
    }
    return true;
}

static esp_err_t task_receipt(xz_transport_t net, const char *session, const cJSON *id, bool modern,
                              const xz_agent_result_t *task)
{
    cJSON *body = cJSON_CreateObject();
    bool ok = cJSON_AddNumberToObject(body, "task_id", task->id) &&
              cJSON_AddStringToObject(body, "status", xz_agent_phase_name(task->phase));
    if (task->phase == XZ_AGENT_RUNNING) {
        ok = ok && cJSON_AddStringToObject(body, "message",
                                           "已接单，正在后台处理。请先告知用户，等用户询问进度时再查结果。");
    } else if (task->text[0]) {
        ok = ok && cJSON_AddStringToObject(body, "result", task->text);
    }
    char *json = ok ? cJSON_PrintUnformatted(body) : NULL;
    esp_err_t err = json ? tool_result(net, session, id, modern, false, json) : ESP_ERR_NO_MEM;
    cJSON_free(json);
    cJSON_Delete(body);
    return err;
}

static esp_err_t task_command(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                              bool modern, const char *name, const cJSON *args)
{
    bool cancel = !strcmp(name, XZ_CANCEL_AGENT);
    const cJSON *number = cJSON_GetObjectItemCaseSensitive(args, "task_id");
    if ((!number && cancel) || cJSON_GetArraySize(args) != (number ? 1 : 0) ||
            (number && (!cJSON_IsNumber(number) || number->valueint <= 0 || number->valueint != number->valuedouble))) {
        return rpc_error(net, session, id, -32602, "Expected a positive integer task_id");
    }
    uint32_t task = number ? (uint32_t)number->valueint : 0;
    if (xz_agent_get(t->owner, task, cancel, &t->result) != ESP_OK) {
        xz_chat_tool(t->owner, name, "failed");
        return tool_result(net, session, id, modern, true, "Agent task not found or no longer retained. Do not resubmit.");
    }
    esp_err_t err = task_receipt(net, session, id, modern, &t->result);
    xz_chat_tool(t->owner, name, err == ESP_OK ? "done" : "undelivered");
    return err;
}

static esp_err_t call(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id, const cJSON *params, bool modern)
{
    const char *name = xz_string(params, "name");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
    if (!name || (args && !cJSON_IsObject(args))) {
        return rpc_error(net, session, id, -32602, "Invalid tool arguments");
    }
    if (t->id) {
        if (!strcmp(session, t->rpc_session) && xz_same_id(t->id, id)) {
            return ESP_OK;
        }
        return tool_result(net, session, id, modern, true, "Another device tool call is running");
    }
    if (!strcmp(name, XZ_GET_AGENT) || !strcmp(name, XZ_CANCEL_AGENT)) {
        return task_command(t, net, session, id, modern, name, args);
    }
    if (!lua_has_exited(t, 0)) {
        return tool_result(net, session, id, modern, true, "Previous script is stopping");
    }
    t->job[0] = 0;
    const xz_script_t *script = NULL;
    bool agent = !strcmp(name, XZ_ASK_AGENT);
    for (size_t i = 0; i < t->owner->script_count; ++i) {
        if (!strcmp(name, t->owner->scripts[i].name)) {
            script = &t->owner->scripts[i];
            break;
        }
    }
    if (!agent && !script) {
        return rpc_error(net, session, id, -32602, "Unknown tool");
    }
    const char *text = xz_string(args, "text");
    if (agent && (!text || !*text || strlen(text) >= XZ_TOOL_RESULT_BYTES)) {
        return rpc_error(net, session, id, -32602, "ask_agent requires bounded nonempty text");
    }
    // MCP can precede hello. Answer on the initiating envelope even if hello arrives first.
    if (strlcpy(t->rpc_session, session, sizeof(t->rpc_session)) >= sizeof(t->rpc_session)) {
        return rpc_error(net, session, id, -32602, "Invalid session");
    }
    t->id = cJSON_Duplicate(id, true);
    t->modern_result = modern;
    if (!t->id) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(t->correlation, sizeof(t->correlation), "%s-%" PRIu32, t->chat, ++t->sequence);
    t->ctx.deadline_us = esp_timer_get_time() + (int64_t)(agent ? XZ_AGENT_INLINE_MS : script->timeout_ms) * 1000;
    t->next_poll = 0;
    esp_err_t err;
    if (agent) {
        err = xz_agent_submit(t->owner, session, id, text, &t->agent_task);
        if (err == ESP_ERR_NOT_FINISHED) {
            char reason[128];
            snprintf(reason, sizeof(reason), "Agent busy with task_id=%" PRIu32 ". New task rejected. Use get_agent_result.",
                     t->agent_task);
            finish(t, false, "rejected");
            xz_chat_tool(t->owner, name, "rejected");
            return tool_result(net, session, id, modern, true, reason);
        }
    } else {
        char *json = args ? cJSON_PrintUnformatted(args) : NULL;
        claw_lua_request_t request = {.path = script->path, .args_json = json ? json : "{}", .timeout_set = true,
                                      .timeout_ms = script->timeout_ms, .on_complete = lua_complete, .completion_ctx = t->lua_finished
                                     };
        err = args && !json ? ESP_ERR_NO_MEM : claw_lua_runtime_submit(t->owner->lua, &request, &t->ctx, t->job);
        t->lua_pending = err == ESP_OK;
        cJSON_free(json);
    }
    if (err != ESP_OK) {
        xz_chat_tool(t->owner, name, "rejected");
        finish(t, true, "rejected");
        return tool_result(net, session, id, modern, true, esp_err_to_name(err));
    }
    t->turn = xz_chat_tool(t->owner, name, "running");
    if (!agent) {
        xSemaphoreTake(t->owner->mutex, portMAX_DELAY);
        ++t->owner->status.lua_calls;
        xSemaphoreGive(t->owner->mutex);
    }
    return ESP_OK;
}

static esp_err_t dispatch(claw_xiaozhi_handle_t owner, xz_tools_t t, xz_transport_t net, const char *session, const cJSON *rpc)
{
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(rpc, "id");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(rpc, "params");
    const char *version = xz_string(rpc, "jsonrpc"), *method = xz_string(rpc, "method");
    // No conversation object is available on an idle MQTT connection.
    if (!t && (!id || !method || (strcmp(method, "initialize") && strcmp(method, "server/discover") &&
                                  strcmp(method, "tools/list") && strcmp(method, "ping")))) {
        return ESP_OK;
    }
    if (!id) {
        if (version && !strcmp(version, "2.0") && method && !strcmp(method, "notifications/cancelled") && t->id &&
                !strcmp(session, t->rpc_session) && xz_same_id(t->id, cJSON_GetObjectItemCaseSensitive(params, "requestId"))) {
            release_call(t);
        }
        return ESP_OK;
    }
    bool valid_id = (cJSON_IsString(id) && strlen(id->valuestring) <= XZ_RPC_ID_BYTES) ||
                    (cJSON_IsNumber(id) && fabs(id->valuedouble) <= 9007199254740991.0 && trunc(id->valuedouble) == id->valuedouble);
    if (!valid_id || !version || strcmp(version, "2.0") || !method) {
        return rpc_error(net, session, valid_id ? id : NULL, -32600, "Invalid request");
    }
    if (params && !cJSON_IsObject(params)) {
        return rpc_error(net, session, id, -32602, "Invalid parameters");
    }
    const cJSON *meta = cJSON_GetObjectItemCaseSensitive(params, "_meta");
    const char *requested_version = xz_string(meta, "io.modelcontextprotocol/protocolVersion");
    bool modern = requested_version || !strcmp(method, "server/discover");
    if (requested_version && strcmp(requested_version, XZ_MODERN_VERSION)) {
        return rpc_error(net, session, id, -32022, "Unsupported MCP version");
    }
    if (!strcmp(method, "tools/call")) {
        return call(t, net, session, id, params, modern);
    }
    cJSON *result = cJSON_CreateObject();
    bool ok = result != NULL;
    if (!strcmp(method, "initialize") || !strcmp(method, "server/discover")) {
        cJSON *cap = cJSON_AddObjectToObject(result, "capabilities");
        ok = cJSON_AddObjectToObject(cap, "tools") != NULL;
        if (!strcmp(method, "initialize")) {
            cJSON *info = cJSON_AddObjectToObject(result, "serverInfo");
            ok = ok && cJSON_AddStringToObject(result, "protocolVersion", XZ_LEGACY_VERSION) &&
                 cJSON_AddStringToObject(info, "name", "esp-claw") && cJSON_AddStringToObject(info, "version", esp_app_get_description()->version);
        } else {
            const char *versions[] = {XZ_MODERN_VERSION, XZ_LEGACY_VERSION};
            cJSON *array = cJSON_CreateStringArray(versions, 2);
            if (!cJSON_AddItemToObject(result, "supportedVersions", array)) {
                cJSON_Delete(array);
                ok = false;
            }
            ok = ok && cJSON_AddStringToObject(result, "cacheScope", "private") && cJSON_AddNumberToObject(result, "ttlMs", 60000);
        }
    } else if (!strcmp(method, "tools/list")) {
        cJSON *list = cJSON_AddArrayToObject(result, "tools");
        ok = describe(list, XZ_ASK_AGENT, "让本机 ESP-Claw Agent 执行新任务。短任务直接回答。返回 running 时先告知用户已转后台，等用户询问再查，勿重复提交。", "text", true) &&
             describe(list, XZ_GET_AGENT, "查询 ESP-Claw 后台任务进度或结果。省略 task_id 查询最近一次任务，重连后也可查询。", "task_id", false) &&
             describe(list, XZ_CANCEL_AGENT, "仅在用户明确要求停止时取消指定 ESP-Claw 任务。先查询编号，已执行的操作无法撤回。", "task_id", true);
        // Idle discovery can race local script registration. Release the lock before publishing.
        xSemaphoreTake(owner->mutex, portMAX_DELAY);
        for (size_t i = 0; ok && i < owner->script_count; ++i) {
            ok = describe(list, owner->scripts[i].name, owner->scripts[i].description, NULL, false);
        }
        xSemaphoreGive(owner->mutex);
    } else if (strcmp(method, "ping")) {
        cJSON_Delete(result); return rpc_error(net, session, id, -32601, "Method not found");
    }
    if (!ok) {
        cJSON_Delete(result);
        return ESP_ERR_NO_MEM;
    }
    return send_result(net, session, id, modern, result);
}

esp_err_t xz_tools_message(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *rpc)
{
    return dispatch(t->owner, t, net, session, rpc);
}

esp_err_t xz_tools_discovery(claw_xiaozhi_handle_t owner, xz_transport_t net, const cJSON *msg)
{
    const char *type = xz_string(msg, "type");
    const char *session = xz_string(msg, "session_id");
    if (!type || strcmp(type, "mcp") || (session && strlen(session) >= XZ_SESSION_BYTES)) {
        return ESP_OK;
    }
    return dispatch(owner, NULL, net, session ? session : "", cJSON_GetObjectItemCaseSensitive(msg, "payload"));
}

esp_err_t xz_tools_poll(xz_tools_t t, xz_transport_t net)
{
    if (!t->id) {
        return ESP_OK;
    }
    int64_t now = esp_timer_get_time();
    if (now < t->next_poll) {
        return ESP_OK;
    }
    t->next_poll = now + XZ_JOB_POLL_US;
    if (t->agent_task) {
        esp_err_t err = xz_agent_get(t->owner, t->agent_task, false, &t->result);
        if (err != ESP_OK) {
            return err;
        }
        xz_agent_phase_t phase = t->result.phase;
        if (phase == XZ_AGENT_RUNNING || phase == XZ_AGENT_CANCELLING) {
            if (now < t->ctx.deadline_us) {
                return ESP_OK;
            }
            xz_agent_detach(t->owner, t->agent_task);
            err = task_receipt(net, t->rpc_session, t->id, t->modern_result, &t->result);
            finish(t, false, "background");
        } else {
            const char *answer = *t->result.text ? t->result.text : xz_agent_phase_name(phase);
            err = tool_result(net, t->rpc_session, t->id, t->modern_result, phase != XZ_AGENT_DONE, answer);
            if (err != ESP_OK) {
                xz_agent_detach(t->owner, t->agent_task);
            }
            finish(t, false, err == ESP_OK ? xz_agent_phase_name(phase) : "undelivered");
        }
        return err;
    }
    if (now >= t->ctx.deadline_us) {
        esp_err_t err = tool_result(net, t->rpc_session, t->id, t->modern_result, true, "Device tool timed out");
        finish(t, true, "timeout");
        return err;
    }
    claw_lua_job_snapshot_t snap = {0};
    esp_err_t err = claw_lua_runtime_get(t->owner->lua, t->job, &t->ctx, &snap);
    if (err == ESP_OK && !claw_lua_job_status_terminal(snap.status)) {
        claw_lua_runtime_snapshot_free(&snap); return ESP_OK;
    }
    bool failed = err != ESP_OK || snap.status != CLAW_LUA_JOB_DONE;
    cJSON *json = err == ESP_OK ? cJSON_Parse(snap.json) : NULL;
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(json, failed ? "error" : "value");
    char *output = value ? cJSON_PrintUnformatted(value) : NULL;
    const char *message = err != ESP_OK ? esp_err_to_name(err) : output;
    if (!message || strlen(message) >= XZ_TOOL_RESULT_BYTES) {
        failed = true; message = "Script returned no inline result or exceeded the device tool limit";
    }
    esp_err_t delivered = tool_result(net, t->rpc_session, t->id, t->modern_result, failed, message);
    cJSON_free(output); cJSON_Delete(json); claw_lua_runtime_snapshot_free(&snap);
    finish(t, failed, failed ? "failed" : delivered == ESP_OK ? "done" : "undelivered");
    return delivered;
}
