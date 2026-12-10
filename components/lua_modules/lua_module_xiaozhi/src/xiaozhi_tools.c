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
#include "esp_log.h"
#include "claw_im_session_command.h"
#include "esp_timer.h"
#include "esp_app_desc.h"

#define XZ_JOB_POLL_US 100000
#define XZ_LEGACY_VERSION "2024-11-05"
#define XZ_MODERN_VERSION "2026-07-28"

struct xz_tools {
    claw_xiaozhi_handle_t owner;
    cJSON *id;
    cJSON *session_call_id, *session_args, *session_reply;
    xz_app_receipt_t last_app;
    char session_peer[XZ_SESSION_BYTES];
    char rpc_session[XZ_SESSION_BYTES];
    claw_execution_context_t ctx;
    char chat[28], correlation[48];
    uint32_t sequence, agent_task, turn, hinted_task, catalogue_generation;
    char hint[sizeof(XZ_AGENT_HINT " 4294967295")];
    claw_lua_job_id_t job;
    int64_t next_poll;
    bool lua_pending, modern_result;
    SemaphoreHandle_t lua_finished;
    xz_task_result_t result;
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
    xSemaphoreTake(owner->mutex, portMAX_DELAY);
    t->catalogue_generation = owner->catalogue_generation;
    xSemaphoreGive(owner->mutex);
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
        xz_agent_detach(t->owner, t->agent_task, false);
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
        cJSON_Delete(t->session_call_id);
        cJSON_Delete(t->session_args);
        cJSON_Delete(t->session_reply);
        cJSON_Delete(t->last_app.rpc_id);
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

static esp_err_t json_result(xz_transport_t net, const char *session, const cJSON *id, bool modern,
                             bool failed, const cJSON *body)
{
    char *json = cJSON_PrintUnformatted(body);
    esp_err_t err = json ? tool_result(net, session, id, modern, failed, json) : ESP_ERR_NO_MEM;
    cJSON_free(json);
    return err;
}

static esp_err_t session_command(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                                 bool modern, const cJSON *args)
{
    const char *action = xz_string(args, "action");
    bool change = action && (!strcmp(action, "create") || !strcmp(action, "select"));
    if (change && t->session_call_id && !strcmp(session, t->session_peer) && xz_same_id(id, t->session_call_id)) {
        if (cJSON_GetArraySize(args) != cJSON_GetArraySize(t->session_args) || !cJSON_Compare(args, t->session_args, true)) {
            return rpc_error(net, session, id, -32602, "Request ID already used with different arguments");
        }
        return json_result(net, session, id, modern, false, t->session_reply);
    }
    if (change && xz_task_get(t->owner, XZ_AGENT, 0, false, &t->result) == ESP_OK &&
            !t->result.claw_session_id && t->result.phase < XZ_TASK_DONE) {
        return tool_result(net, session, id, modern, true, "Agent is resolving the current session");
    }
    cJSON *saved_id = change ? cJSON_Duplicate(id, true) : NULL;
    cJSON *saved_args = change ? cJSON_Duplicate(args, true) : NULL;
    if (change && (!saved_id || !saved_args)) {
        cJSON_Delete(saved_args);
        cJSON_Delete(saved_id);
        return ESP_ERR_NO_MEM;
    }
    cJSON *body = NULL;
    esp_err_t err = xz_sessions_command(t->owner, args, &body);
    xz_chat_tool(t->owner, XZ_AGENT_SESSIONS, err == ESP_OK ? "done" : "failed");
    if (err != ESP_OK) {
        cJSON_Delete(saved_id);
        cJSON_Delete(saved_args);
        if (err == ESP_ERR_INVALID_ARG) {
            return rpc_error(net, session, id, -32602, "Expected list(query?, cursor?), select(claw_session_id) or create(title?)");
        }
        return tool_result(net, session, id, modern, true, esp_err_to_name(err));
    }
    err = json_result(net, session, id, modern, false, body);
    if (change) {
        // A retransmission after a lost reply must not create another session.
        cJSON_Delete(t->session_call_id);
        cJSON_Delete(t->session_args);
        cJSON_Delete(t->session_reply);
        strlcpy(t->session_peer, session, sizeof(t->session_peer));
        t->session_call_id = saved_id;
        t->session_args = saved_args;
        t->session_reply = body;
    } else {
        cJSON_Delete(body);
    }
    return err;
}

static esp_err_t task_receipt(claw_xiaozhi_handle_t owner, xz_transport_t net, const char *session, const cJSON *id, bool modern,
                              const xz_task_result_t *task)
{
    cJSON *body = cJSON_CreateObject();
    bool lua = task->script[0] != 0;
    bool ok = cJSON_AddNumberToObject(body, "task_id", task->id) &&
              (!lua || cJSON_AddStringToObject(body, "script", task->script)) &&
              cJSON_AddStringToObject(body, "status", task->request_id ? "needs_approval" : xz_task_phase_name(task->phase));
    if (ok && !lua) {
        claw_im_session_info_t info;
        const char *title = task->title;
        if (task->claw_session_id &&
                claw_im_catalog_get_by_session_id(owner->catalog, task->claw_session_id, &info) == ESP_OK) {
            title = info.title;
        }
        ok = (task->claw_session_id ? cJSON_AddNumberToObject(body, "claw_session_id", task->claw_session_id) :
              cJSON_AddNullToObject(body, "claw_session_id")) && cJSON_AddStringToObject(body, "title", title) &&
             cJSON_AddStringToObject(body, "result", task->text);
    }
    if (task->request_id) {
        ok = ok && cJSON_AddNumberToObject(body, "request_id", task->request_id) &&
             cJSON_AddStringToObject(body, "tool", task->approval_tool) &&
             cJSON_AddStringToObject(body, "message", "需要在设备端确认权限。语音无法批准，请勿通过 ask_agent 发送确认。");
    } else if (task->phase == XZ_TASK_RUNNING) {
        ok = ok && cJSON_AddStringToObject(body, "message", lua ?
                                           "已接单，正在后台处理。请先告知用户，等用户询问进度时再查结果。" :
                                           "请简短告知用户后台处理中，可追问进度，勿承诺自动播报。收到 " XZ_AGENT_HINT " N 或用户追问时，"
                                           "调用 " XZ_GET_AGENT " 查询该编号，按状态和结果播报。勿重复提交或猜测结果。");
    } else if (lua && task->phase == XZ_TASK_DONE) {
        ok = ok && cJSON_AddRawToObject(body, "result", task->text);
    } else if (lua && task->text[0]) {
        ok = ok && cJSON_AddStringToObject(body, "error", task->text);
    }
    bool error = !lua && (task->phase == XZ_TASK_FAILED || task->phase == XZ_TASK_BUSY || task->phase == XZ_TASK_TIMEOUT);
    esp_err_t err = ok ? json_result(net, session, id, modern, error, body) : ESP_ERR_NO_MEM;
    cJSON_Delete(body);
    return err;
}

static esp_err_t task_command(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                              bool modern, const char *name, const cJSON *args)
{
    bool cancel = !strcmp(name, XZ_CANCEL_AGENT) || !strcmp(name, XZ_CANCEL_LUA);
    xz_task_kind_t kind = !strcmp(name, XZ_GET_LUA) || !strcmp(name, XZ_CANCEL_LUA) ? XZ_LUA : XZ_AGENT;
    const cJSON *number = cJSON_GetObjectItemCaseSensitive(args, "task_id");
    if ((!number && cancel) || cJSON_GetArraySize(args) != (number ? 1 : 0) ||
            (number && (!cJSON_IsNumber(number) || number->valueint <= 0 || number->valueint != number->valuedouble))) {
        return rpc_error(net, session, id, -32602, "Expected a positive integer task_id");
    }
    uint32_t task = number ? (uint32_t)number->valueint : 0;
    if (t->hinted_task) {
        if (task && task != t->hinted_task) {
            return tool_result(net, session, id, modern, true, "Use the task_id from " XZ_AGENT_HINT);
        }
        task = t->hinted_task;
    }
    esp_err_t err = xz_task_get(t->owner, kind, task, cancel, &t->result);
    if (err != ESP_OK) {
        xz_chat_tool(t->owner, name, "failed");
        return tool_result(net, session, id, modern, true, err == ESP_ERR_NOT_FOUND ?
                           "Task not found or no longer retained. Do not resubmit." : esp_err_to_name(err));
    }
    err = task_receipt(t->owner, net, session, id, modern, &t->result);
    if (err == ESP_OK && kind == XZ_AGENT && (cancel || t->result.phase >= XZ_TASK_DONE)) {
        xz_agent_dismiss_hint(t->owner, t->result.id);
        if (!cancel && t->hinted_task == t->result.id) {
            xSemaphoreTake(t->owner->mutex, portMAX_DELAY);
            t->owner->status.agent_hint_read = true;
            xSemaphoreGive(t->owner->mutex);
        }
        ESP_LOGI("xiaozhi", "%s task=%" PRIu32 " status=%s", name, t->result.id, xz_task_phase_name(t->result.phase));
    }
    xz_chat_tool(t->owner, name, err == ESP_OK ? "done" : "undelivered");
    return err;
}

static esp_err_t run_async(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                           bool modern, const cJSON *args, const xz_script_t *script, const char *source)
{
    const char *name = xz_string(args, "script");
    const cJSON *inputs = cJSON_GetObjectItemCaseSensitive(args, "args");
    if (!script || !script->async || cJSON_GetArraySize(args) != (inputs ? 2 : 1) ||
            !xz_script_accepts(script, inputs)) {
        return rpc_error(net, session, id, -32602, "Expected a listed script and its declared args");
    }
    uint32_t task = 0;
    char *json = inputs ? cJSON_PrintUnformatted(inputs) : NULL;
    esp_err_t err = inputs && !json ? ESP_ERR_NO_MEM :
                    xz_task_submit(t->owner, session, id, script, source, json ? json : "{}", 0, &task);
    cJSON_free(json);
    if (err != ESP_OK) {
        xz_chat_tool(t->owner, name, "rejected");
        if (err == ESP_ERR_NOT_FINISHED) {
            char reason[128];
            snprintf(reason, sizeof(reason), "Lua busy with task_id=%" PRIu32 ". New task rejected. Use " XZ_GET_LUA ".", task);
            return tool_result(net, session, id, modern, true, reason);
        }
        return tool_result(net, session, id, modern, true, err == CLAW_LUA_ERR_BUSY ? "Lua runtime busy" : esp_err_to_name(err));
    }
    // A repeated RPC can refer to an already completed task.
    err = xz_task_get(t->owner, XZ_LUA, task, false, &t->result);
    if (err == ESP_OK) {
        err = task_receipt(t->owner, net, session, id, modern, &t->result);
    }
    const char *phase = t->result.phase == XZ_TASK_RUNNING ? "background" : xz_task_phase_name(t->result.phase);
    xz_chat_tool(t->owner, name, err == ESP_OK ? phase : "undelivered");
    return err;
}

static esp_err_t call(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id, const cJSON *params, bool modern, const xz_script_t *script, const char *source)
{
    const char *name = xz_string(params, "name");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
    if (!name || strlen(session) >= XZ_SESSION_BYTES || (args && !cJSON_IsObject(args))) {
        return rpc_error(net, session, id, -32602, "Invalid tool arguments");
    }
    if (t->id) {
        if (!strcmp(session, t->rpc_session) && xz_same_id(t->id, id)) {
            return ESP_OK;
        }
        return tool_result(net, session, id, modern, true, "Another device tool call is running");
    }
    if (t->hinted_task && strcmp(name, XZ_GET_AGENT)) {
        return tool_result(net, session, id, modern, true, "Device notice only. Use " XZ_GET_AGENT ".");
    }
    if (!strcmp(name, XZ_AGENT_SESSIONS)) {
        return session_command(t, net, session, id, modern, args);
    }
    if (t->owner->apps && !strcmp(name, t->owner->app_tool_name)) {
        cJSON *body = NULL;
        snprintf(t->correlation, sizeof(t->correlation), "%s-%" PRIu32, t->chat, ++t->sequence);
        esp_err_t err = xz_desktop_command(t->owner, session, id, args, &t->ctx, &t->last_app, &body);
        xz_chat_tool(t->owner, name, err == ESP_OK ? "done" : "failed");
        if (err == ESP_ERR_INVALID_ARG) {
            return rpc_error(net, session, id, -32602, "Expected list(cursor?) or open(app_id) with a distinct request ID");
        }
        if (err != ESP_OK) {
            const char *reason = err == CLAW_LUA_ERR_BUSY ? "busy: another foreground job is active" :
                                 err == CLAW_APP_ERR_ENTRY_UNREADABLE ? "app_unreadable: the installed App entry could not be read" :
                                 err == ESP_ERR_NOT_FOUND ? "app_not_found: use list to find a desktop App" : esp_err_to_name(err);
            return tool_result(net, session, id, modern, true, reason);
        }
        err = json_result(net, session, id, modern, false, body);
        cJSON_Delete(body);
        return err;
    }
    if (!strcmp(name, XZ_GET_AGENT) || !strcmp(name, XZ_CANCEL_AGENT) || !strcmp(name, XZ_GET_LUA) || !strcmp(name, XZ_CANCEL_LUA)) {
        return task_command(t, net, session, id, modern, name, args);
    }
    if (!lua_has_exited(t, 0)) {
        return tool_result(net, session, id, modern, true, "Previous script is stopping");
    }
    t->job[0] = 0;
    if (!strcmp(name, XZ_RUN_LUA)) {
        return run_async(t, net, session, id, modern, args, script, source);
    }
    bool agent = !strcmp(name, XZ_ASK_AGENT);
    if (!agent && !script) {
        return rpc_error(net, session, id, -32602, "Unknown tool");
    }
    if (script && !xz_script_accepts(script, args)) {
        return rpc_error(net, session, id, -32602, "Arguments do not match the registered script");
    }
    const char *text = xz_string(args, "text");
    const cJSON *target = cJSON_GetObjectItemCaseSensitive(args, "claw_session_id");
    uint32_t sid = 0;
    if (agent && (!text || !text[strspn(text, " \t\r\n")] || strlen(text) >= XZ_TOOL_RESULT_BYTES ||
                  claw_im_session_command_matches(text) || cJSON_GetArraySize(args) != 1 + !!target ||
                  (target && !xz_uint(target, 1, &sid)))) {
        return rpc_error(net, session, id, -32602, "Expected text and optional positive claw_session_id. Use agent_sessions for session commands.");
    }
    // MCP can precede hello. Answer on the initiating envelope even if hello arrives first.
    strlcpy(t->rpc_session, session, sizeof(t->rpc_session));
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
        err = xz_task_submit(t->owner, session, id, NULL, NULL, text, sid, &t->agent_task);
        if (err == ESP_ERR_NOT_FINISHED) {
            err = xz_task_get(t->owner, XZ_AGENT, t->agent_task, false, &t->result);
            finish(t, false, "rejected");
            xz_chat_tool(t->owner, name, "rejected");
            if (err != ESP_OK) {
                return err;
            }
            t->result.phase = XZ_TASK_BUSY;
            t->result.request_id = 0;
            strlcpy(t->result.text, "Agent busy. New input rejected. Use get_agent_result for this task.",
                    sizeof(t->result.text));
            return task_receipt(t->owner, net, session, id, modern, &t->result);
        }
    } else {
        char *json = args ? cJSON_PrintUnformatted(args) : NULL;
        claw_lua_request_t request = {.code = source, .path = source ? NULL : script->path, .args_json = json ? json : "{}", .timeout_set = true,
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
        const char *name = xz_string(params, "name");
        if (name && !strcmp(name, XZ_RUN_LUA)) {
            name = xz_string(cJSON_GetObjectItemCaseSensitive(params, "arguments"), "script");
        }
        xz_script_t *script;
        char *source;
        esp_err_t err = xz_script_open(owner, name, &script, &source);
        err = err == ESP_OK ? call(t, net, session, id, params, modern, script, source) :
              tool_result(net, session, id, modern, true, "Could not load the published Lua script");
        // Lua submit synchronously copies the selected version into the job.
        free(source);
        xz_script_release(script);
        return err;
    }
    cJSON *result = cJSON_CreateObject();
    bool ok = result != NULL;
    if (!strcmp(method, "initialize") || !strcmp(method, "server/discover")) {
        cJSON *cap = cJSON_AddObjectToObject(result, "capabilities");
        cJSON *tools = cJSON_AddObjectToObject(cap, "tools");
        ok = tools && (modern || cJSON_AddTrueToObject(tools, "listChanged"));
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
        esp_err_t err = xz_add_tool_list(owner, cJSON_GetObjectItemCaseSensitive(params, "cursor"), result);
        if (err == ESP_ERR_INVALID_ARG) {
            cJSON_Delete(result);
            return rpc_error(net, session, id, -32602, "Invalid or stale tool list cursor. Restart tools/list without a cursor.");
        }
        ok = err == ESP_OK;
    } else if (strcmp(method, "ping")) {
        cJSON_Delete(result); return rpc_error(net, session, id, -32601, "Method not found");
    }
    if (!ok) {
        cJSON_Delete(result);
        return ESP_ERR_NO_MEM;
    }
    return send_result(net, session, id, modern, result);
}

esp_err_t xz_tools_notify(xz_tools_t t, xz_transport_t net, const char *session)
{
    xSemaphoreTake(t->owner->mutex, portMAX_DELAY);
    uint32_t generation = t->owner->catalogue_generation;
    xSemaphoreGive(t->owner->mutex);
    if (generation == t->catalogue_generation || t->id) {
        return ESP_OK;
    }
    cJSON *msg = cJSON_CreateObject();
    cJSON *rpc = cJSON_AddObjectToObject(msg, "payload");
    bool ok = rpc && cJSON_AddStringToObject(msg, "type", "mcp") && cJSON_AddStringToObject(msg, "session_id", session) &&
              cJSON_AddStringToObject(rpc, "jsonrpc", "2.0") && cJSON_AddStringToObject(rpc, "method", "notifications/tools/list_changed");
    esp_err_t err = ok ? xz_transport_json(net, msg) : ESP_ERR_NO_MEM;
    cJSON_Delete(msg);
    if (err == ESP_OK) {
        t->catalogue_generation = generation;
    }
    return err;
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

void xz_tools_on_listen(xz_tools_t t)
{
    t->hinted_task = 0;
}

bool xz_tools_hint_echo(xz_tools_t t, const char *text)
{
    if (t->hinted_task && text && !strcmp(text, t->hint)) {
        return true;
    }
    // A real utterance takes precedence, including when detect was ignored.
    t->hinted_task = 0;
    return false;
}

void xz_tools_on_quiet(xz_tools_t t, xz_transport_t net, const char *session)
{
    if (t->id || t->hinted_task) {
        return;
    }
    uint32_t task = xz_agent_take_hint(t->owner, session);
    if (!task) {
        return;
    }
    snprintf(t->hint, sizeof(t->hint), XZ_AGENT_HINT " %" PRIu32, task);
    cJSON *msg = cJSON_CreateObject();
    bool ok = cJSON_AddStringToObject(msg, "session_id", session) &&
              cJSON_AddStringToObject(msg, "type", "listen") &&
              cJSON_AddStringToObject(msg, "state", "detect") &&
              cJSON_AddStringToObject(msg, "text", t->hint);
    if (atomic_load(&t->owner->ending)) {
        cJSON_Delete(msg);
        return;
    }
    esp_err_t err = ok ? xz_transport_json(net, msg) : ESP_ERR_NO_MEM;
    cJSON_Delete(msg);
    if (err == ESP_OK) {
        t->hinted_task = task;
        xSemaphoreTake(t->owner->mutex, portMAX_DELAY);
        t->owner->status.agent_hint_id = task;
        t->owner->status.agent_hint_read = false;
        xSemaphoreGive(t->owner->mutex);
        ESP_LOGI("xiaozhi", "Sent %s", t->hint);
    } else {
        ESP_LOGW("xiaozhi", "Task hint failed: %s", esp_err_to_name(err));
    }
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
        esp_err_t err = xz_task_get(t->owner, XZ_AGENT, t->agent_task, false, &t->result);
        if (err != ESP_OK) {
            return err;
        }
        xz_task_phase_t phase = t->result.phase;
        if (phase == XZ_TASK_RUNNING || phase == XZ_TASK_CANCELLING) {
            if (!t->result.claw_session_id || (now < t->ctx.deadline_us && !t->result.request_id)) {
                return ESP_OK;
            }
            err = task_receipt(t->owner, net, t->rpc_session, t->id, t->modern_result, &t->result);
            xz_agent_detach(t->owner, t->agent_task, err == ESP_OK && phase == XZ_TASK_RUNNING);
            finish(t, false, "background");
        } else {
            err = task_receipt(t->owner, net, t->rpc_session, t->id, t->modern_result, &t->result);
            if (err != ESP_OK) {
                xz_agent_detach(t->owner, t->agent_task, false);
            } else {
                xz_agent_dismiss_hint(t->owner, t->agent_task);
            }
            finish(t, false, err == ESP_OK ? xz_task_phase_name(phase) : "undelivered");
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
    xz_task_phase_t phase = xz_lua_result(&snap, err, t->result.text);
    claw_lua_runtime_snapshot_free(&snap);
    bool failed = phase != XZ_TASK_DONE;
    esp_err_t delivered = tool_result(net, t->rpc_session, t->id, t->modern_result, failed, t->result.text);
    finish(t, failed, delivered == ESP_OK ? xz_task_phase_name(phase) : "undelivered");
    return delivered;
}
