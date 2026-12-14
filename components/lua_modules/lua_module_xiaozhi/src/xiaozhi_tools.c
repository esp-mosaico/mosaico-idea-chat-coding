/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "claw_im_session_command.h"
#include "esp_timer.h"
#include "esp_app_desc.h"

#define XZ_LOG_BYTES 1024
#define XZ_COMMAND_TIMEOUT_MS 10000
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
    uint32_t task, turn, hinted_task, catalogue_generation;
    char command[XZ_TOOL_NAME];
    cJSON *command_args;
    bool dismiss_hint, read_hint, command_failed;
    char hint[sizeof(XZ_AGENT_HINT " 4294967295")];
    xz_task_kind_t kind, hinted_kind;
    int64_t next_poll, agent_yield_us;
    bool modern_result, canonical;
    xz_task_result_t result;
};

esp_err_t xz_tools_open(claw_xiaozhi_handle_t owner, xz_tools_t *out)
{
    xz_tools_t t = calloc(1, sizeof(*t));
    if (!t) {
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

static void finish(xz_tools_t t, bool cancel, const char *phase)
{
    if (t->turn) {
        xz_chat_complete(t->owner, t->turn, phase);
        t->turn = 0;
    }
    if (cancel && t->task && t->kind == XZ_DIRECT) {
        esp_err_t err = xz_task_get(t->owner, t->kind, t->task, true, &t->result);
        if (err != ESP_OK) {
            ESP_LOGW("xiaozhi", "Cancel pending Lua call: %s", esp_err_to_name(err));
        }
    }
    if (t->command[0]) {
        if (cancel) {
            (void)claw_event_router_cancel_event(t->owner->router, t->correlation, &t->ctx);
        }
        cJSON_Delete(t->command_args);
        t->command_args = NULL;
        t->command[0] = 0;
        t->dismiss_hint = t->read_hint = t->command_failed = false;
    }
    xz_task_drop_payload(&t->result);
    t->task = 0;
    cJSON_Delete(t->id);
    t->id = NULL;
}

static void release_call(xz_tools_t t)
{
    // The peer stopped waiting for this RPC. An accepted Agent job outlives it.
    bool agent = t->task && t->kind == XZ_AGENT;
    if (agent) {
        xz_task_detach(t->owner, XZ_AGENT, t->task, false);
    }
    finish(t, !agent, agent ? "background" : "cancelled");
}

void xz_tools_close(xz_tools_t t)
{
    if (t) {
        release_call(t);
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

static esp_err_t command_error(char **json, esp_err_t error, const char *message)
{
    cJSON *body = cJSON_CreateObject();
    if (cJSON_AddStringToObject(body, "code", error == ESP_ERR_INVALID_ARG ? "invalid_params" : "tool_failed") &&
            cJSON_AddStringToObject(body, "message", message)) {
        *json = cJSON_PrintUnformatted(body);
    }
    cJSON_Delete(body);
    return *json ? error : ESP_ERR_NO_MEM;
}

static esp_err_t encode(char **json, const cJSON *value)
{
    *json = cJSON_PrintUnformatted(value);
    return *json ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t session_command(xz_tools_t t, const cJSON *args, char **json)
{
    const char *session = t->rpc_session;
    const cJSON *id = t->id;
    const char *action = xz_string(args, "action");
    bool change = action && (!strcmp(action, "create") || !strcmp(action, "select"));
    if (change && t->session_call_id && !strcmp(session, t->session_peer) && xz_same_id(id, t->session_call_id)) {
        if (cJSON_GetArraySize(args) != cJSON_GetArraySize(t->session_args) || !cJSON_Compare(args, t->session_args, true)) {
            return command_error(json, ESP_ERR_INVALID_ARG, "Request ID already used with different arguments");
        }
        return encode(json, t->session_reply);
    }
    if (change && xz_task_get(t->owner, XZ_AGENT, 0, false, &t->result) == ESP_OK &&
            !t->result.claw_session_id && t->result.phase < XZ_TASK_DONE) {
        return command_error(json, ESP_FAIL, "Agent is resolving the current session");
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
    if (err != ESP_OK) {
        cJSON_Delete(saved_id);
        cJSON_Delete(saved_args);
        if (err == ESP_ERR_INVALID_ARG) {
            return command_error(json, ESP_ERR_INVALID_ARG, "Expected list(query?, cursor?), select(claw_session_id) or create(title?)");
        }
        return command_error(json, ESP_FAIL, esp_err_to_name(err));
    }
    err = encode(json, body);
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

typedef enum { XZ_RECEIPT_LEGACY, XZ_RECEIPT_JOB, XZ_RECEIPT_EXEC } xz_receipt_t;

static esp_err_t task_json(claw_xiaozhi_handle_t owner, const xz_task_result_t *task, xz_receipt_t mode,
                           char **json, bool *failed)
{
    cJSON *body = cJSON_CreateObject();
    const char *text = xz_task_text(task);
    bool lua = task->script[0] != 0;
    bool canonical = mode != XZ_RECEIPT_LEGACY;
    const char *status = canonical ? xz_lua_status_name(task->phase) : xz_task_phase_name(task->phase);
    bool ok = cJSON_AddNumberToObject(body, "task_id", task->id) &&
              (!lua || (cJSON_AddStringToObject(body, "script", task->script) &&
                        cJSON_AddStringToObject(body, "job_id", task->job_id) &&
                        (task->phase != XZ_TASK_RUNNING || cJSON_AddTrueToObject(body, "accepted")))) &&
              cJSON_AddStringToObject(body, "status", task->request_id ? "needs_approval" : status);
    if (ok && !lua) {
        claw_im_session_info_t info;
        const char *title = task->title;
        if (task->claw_session_id &&
                claw_im_catalog_get_by_session_id(owner->catalog, task->claw_session_id, &info) == ESP_OK) {
            title = info.title;
        }
        ok = (task->claw_session_id ? cJSON_AddNumberToObject(body, "claw_session_id", task->claw_session_id) :
              cJSON_AddNullToObject(body, "claw_session_id")) && cJSON_AddStringToObject(body, "title", title) &&
             cJSON_AddStringToObject(body, "result", text);
    }
    if (task->request_id) {
        ok = ok && cJSON_AddNumberToObject(body, "request_id", task->request_id) &&
             cJSON_AddStringToObject(body, "tool", task->approval_tool) &&
             cJSON_AddStringToObject(body, "message", "需要在设备端确认权限。语音无法批准，请勿通过 ask_agent 发送确认。");
    } else if (task->phase == XZ_TASK_RUNNING) {
        ok = ok && cJSON_AddStringToObject(body, "message", lua ?
                                           "已接单，请告知用户正在后台处理。收到 " XZ_LUA_HINT " N 或用户追问时用 " XZ_GET_LUA " 查询，勿重复提交。" :
                                           "请简短告知用户后台处理中，可追问进度，勿承诺自动播报。收到 " XZ_AGENT_HINT " N 或用户追问时，"
                                           "调用 " XZ_GET_AGENT " 查询该编号，按状态和结果播报。勿重复提交或猜测结果。");
    } else if (task->delivery_error) {
        ok = ok && cJSON_AddStringToObject(body, "delivery_error", task->delivery_error) &&
             cJSON_AddStringToObject(body, "message", "执行状态见 status，结果无法通过语音返回，请勿重复执行。");
    } else if (lua && task->phase == XZ_TASK_DONE) {
        ok = ok && task->payload && cJSON_AddRawToObject(body, canonical ? "value" : "result", text);
    } else if (lua && text[0]) {
        ok = ok && cJSON_AddStringToObject(body, "error", text);
    }
    // A successful status query can describe a failed job.
    *failed = mode == XZ_RECEIPT_EXEC ? task->phase > XZ_TASK_DONE :
              !lua && (task->phase == XZ_TASK_FAILED || task->phase == XZ_TASK_BUSY || task->phase == XZ_TASK_TIMEOUT);
    esp_err_t err = ok ? encode(json, body) : ESP_ERR_NO_MEM;
    cJSON_Delete(body);
    return err;
}

static esp_err_t task_receipt(claw_xiaozhi_handle_t owner, xz_transport_t net, const char *session, const cJSON *id, bool modern,
                              const xz_task_result_t *task, xz_receipt_t mode)
{
    char *json = NULL;
    bool failed = false;
    esp_err_t err = task_json(owner, task, mode, &json, &failed);
    if (err == ESP_OK) {
        err = tool_result(net, session, id, modern, failed, json);
    }
    cJSON_free(json);
    return err;
}

static esp_err_t task_command(xz_tools_t t, const char *name, const cJSON *args, char **json)
{
    bool cancel = !strcmp(name, XZ_CANCEL_AGENT) || !strcmp(name, XZ_CANCEL_LUA);
    xz_task_kind_t kind = !strcmp(name, XZ_GET_LUA) || !strcmp(name, XZ_CANCEL_LUA) ? XZ_LUA : XZ_AGENT;
    const cJSON *number = cJSON_GetObjectItemCaseSensitive(args, "task_id");
    if ((!number && cancel) || cJSON_GetArraySize(args) != (number ? 1 : 0) ||
            (number && (!cJSON_IsNumber(number) || number->valueint <= 0 || number->valueint != number->valuedouble))) {
        return command_error(json, ESP_ERR_INVALID_ARG, "Expected a positive integer task_id");
    }
    uint32_t task = number ? (uint32_t)number->valueint : 0;
    if (t->hinted_task) {
        if (task && task != t->hinted_task) {
            return command_error(json, ESP_FAIL, "Use the indicated task_id");
        }
        task = t->hinted_task;
    }
    esp_err_t err = xz_task_get(t->owner, kind, task, cancel, &t->result);
    if (err != ESP_OK) {
        return command_error(json, ESP_FAIL, err == ESP_ERR_NOT_FOUND ?
                             "Task not found or no longer retained. Do not resubmit." : esp_err_to_name(err));
    }
    t->kind = kind;
    t->dismiss_hint = cancel || t->result.phase >= XZ_TASK_DONE;
    t->read_hint = kind == XZ_AGENT && !cancel && t->hinted_task == t->result.id;
    return task_json(t->owner, &t->result, XZ_RECEIPT_LEGACY, json, &t->command_failed);
}

static esp_err_t lua_control(xz_tools_t t, const char *name, const cJSON *args, char **json)
{
    bool cancel = !strcmp(name, XZ_LUA_STOP);
    const char *action = cancel ? "stop" : xz_string(args, "action");
    const char *job = xz_string(args, "job_id");
    int fields = cJSON_GetArraySize(args);
    if (action && !strcmp(action, "list") && fields == 1) {
        cJSON *list = cJSON_CreateArray();
        esp_err_t err = list ? xz_lua_list(t->owner, list) : ESP_ERR_NO_MEM;
        if (err == ESP_OK) {
            err = encode(json, list);
        }
        cJSON_Delete(list);
        return err;
    }
    if (!job || !*job || !action) {
        return command_error(json, ESP_ERR_INVALID_ARG, "Expected a voice Lua job_id");
    }
    esp_err_t err;
    if (!strcmp(action, "tail")) {
        const cJSON *limit = cJSON_GetObjectItemCaseSensitive(args, "max_bytes");
        const cJSON *offset = cJSON_GetObjectItemCaseSensitive(args, "since_seq");
        uint32_t bytes = XZ_LOG_BYTES;
        if (fields != 2 + !!limit + !!offset || (limit && (!xz_uint(limit, 1, &bytes) || bytes > XZ_LOG_BYTES)) ||
                (offset && (!cJSON_IsString(offset) || !*offset->valuestring ||
                            strspn(offset->valuestring, "0123456789") != strlen(offset->valuestring)))) {
            return command_error(json, ESP_ERR_INVALID_ARG, "Invalid log range");
        }
        errno = 0;
        uint64_t since = offset ? strtoull(offset->valuestring, NULL, 10) : 0;
        if (errno == ERANGE) {
            return command_error(json, ESP_ERR_INVALID_ARG, "Invalid log offset");
        }
        err = xz_lua_tail(t->owner, job, since, bytes, json);
        if (err == ESP_OK) {
            return ESP_OK;
        }
    } else if (fields == (cancel ? 1 : 2) && (cancel || !strcmp(action, "get"))) {
        err = xz_lua_select(t->owner, job, cancel, &t->result);
        if (err == ESP_OK) {
            t->kind = XZ_LUA;
            t->dismiss_hint = cancel || t->result.phase >= XZ_TASK_DONE;
            return task_json(t->owner, &t->result, XZ_RECEIPT_JOB, json, &t->command_failed);
        }
    } else {
        return command_error(json, ESP_ERR_INVALID_ARG, "Invalid Lua job operation");
    }
    return command_error(json, ESP_FAIL, esp_err_to_name(err));
}

// Router dispatches on the voice worker. No transport or borrowed MCP
// envelope crosses into the coordinator, including during disconnection.
static esp_err_t serve_command(void *arg, char **json)
{
    xz_tools_t t = arg;
    const char *name = t->command;
    const cJSON *args = t->command_args;
    if (!strcmp(name, XZ_AGENT_SESSIONS)) {
        return session_command(t, args, json);
    }
    if (!strcmp(name, XZ_LUA_JOBS) || !strcmp(name, XZ_LUA_STOP)) {
        return lua_control(t, name, args, json);
    }
    if (t->owner->apps && !strcmp(name, t->owner->app_tool_name)) {
        cJSON *body = NULL;
        esp_err_t err = xz_desktop_command(t->owner, t->rpc_session, t->id, args, &t->ctx, &t->last_app, &body);
        if (err != ESP_OK) {
            const char *reason = err == ESP_ERR_INVALID_ARG ? "Expected list(cursor?) or open(app_id) with a distinct request ID" :
                                 err == CLAW_LUA_ERR_BUSY ? "busy: another foreground job is active" :
                                 err == CLAW_APP_ERR_ENTRY_UNREADABLE ? "app_unreadable: the installed App entry could not be read" :
                                 err == ESP_ERR_NOT_FOUND ? "app_not_found: use list to find a desktop App" : esp_err_to_name(err);
            return command_error(json, err, reason);
        }
        err = encode(json, body);
        cJSON_Delete(body);
        return err;
    }
    return task_command(t, name, args, json);
}

static esp_err_t start_command(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                               bool modern, const char *name, const cJSON *args)
{
    t->id = cJSON_Duplicate(id, true);
    t->command_args = args ? cJSON_Duplicate(args, true) : cJSON_CreateObject();
    strlcpy(t->command, name, sizeof(t->command));
    strlcpy(t->rpc_session, session, sizeof(t->rpc_session));
    t->modern_result = modern;
    snprintf(t->correlation, sizeof(t->correlation), "voice-cmd-%016" PRIx64, (uint64_t)esp_timer_get_time());
    const claw_router_responder_t responder = {.command = true, .timeout_ms = XZ_COMMAND_TIMEOUT_MS};
    char *json = t->command_args ? cJSON_PrintUnformatted(t->command_args) : NULL;
    esp_err_t err = t->id && json ?
                    xz_request_tool(t->owner, &t->ctx, t->correlation, name, json, &responder, NULL, NULL) : ESP_ERR_NO_MEM;
    cJSON_free(json);
    if (err != ESP_OK) {
        finish(t, false, "rejected");
        return tool_result(net, session, id, modern, true, esp_err_to_name(err));
    }
    return ESP_OK;
}

static esp_err_t poll_command(xz_tools_t t, xz_transport_t net)
{
    claw_result_handle_t result = NULL;
    esp_err_t err = claw_event_router_poll_command(t->owner->router, t->correlation, &t->ctx, serve_command, t, &result);
    if (err == ESP_ERR_NOT_FINISHED) {
        return ESP_OK;
    }
    bool value = result && claw_result_kind(result) == CLAW_RESULT_VALUE;
    if (value) {
        err = tool_result(net, t->rpc_session, t->id, t->modern_result, t->command_failed, claw_result_data(result));
    } else {
        cJSON *error = result && claw_result_kind(result) == CLAW_RESULT_ERROR ? cJSON_Parse(claw_result_data(result)) : NULL;
        const char *code = xz_string(error, "code");
        const char *message = xz_string(error, "message");
        if (code && !strcmp(code, "invalid_params")) {
            err = rpc_error(net, t->rpc_session, t->id, -32602, message);
        } else {
            err = tool_result(net, t->rpc_session, t->id, t->modern_result, true, message ? message :
                              code ? code : err != ESP_OK ? esp_err_to_name(err) : "No inline command reply");
        }
        cJSON_Delete(error);
    }
    claw_result_release(result);
    if (err == ESP_OK && value && t->dismiss_hint) {
        xz_task_dismiss_hint(t->owner, t->kind, t->result.id);
        if (t->read_hint) {
            xSemaphoreTake(t->owner->mutex, portMAX_DELAY);
            t->owner->status.agent_hint_read = true;
            xSemaphoreGive(t->owner->mutex);
        }
    }
    const char *phase = err != ESP_OK ? "undelivered" : value ? "done" : "failed";
    xz_chat_tool(t->owner, t->command, phase);
    finish(t, false, phase);
    return err;
}

static esp_err_t start_lua(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id, bool modern,
                           const char *name, const cJSON *args, const xz_script_t *script, const char *source, bool wrapper)
{
    bool legacy = !strcmp(name, XZ_RUN_LUA);
    bool canonical = wrapper && !legacy;
    bool background = wrapper && strcmp(name, XZ_LUA_EXEC);
    const cJSON *inputs = wrapper ? cJSON_GetObjectItemCaseSensitive(args, "args") : args;
    const cJSON *timeout = canonical ? cJSON_GetObjectItemCaseSensitive(args, "timeout_ms") : NULL;
    const cJSON *yield = canonical && !background ? cJSON_GetObjectItemCaseSensitive(args, "yield_time_ms") : NULL;
    uint32_t ms = script ? script->timeout_ms : 0, wait = 0;
    if (!script || (background && !script->async) ||
            (wrapper && cJSON_GetArraySize(args) != 1 + !!inputs + !!timeout + !!yield) ||
            (timeout && (!xz_uint(timeout, 1, &ms) || ms > script->timeout_ms)) ||
            (yield && (!xz_uint(yield, 0, &wait) || (wait && !script->async))) || !xz_script_accepts(script, inputs)) {
        return rpc_error(net, session, id, -32602, "Expected a registered script with valid arguments and limits");
    }
    xz_lua_call_t lua = {
        .script = script, .source = source, .timeout_ms = ms, .yield_time_ms = yield ? &wait : NULL, .background = background
    };
    if (!background) {
        t->id = cJSON_Duplicate(id, true);
        if (!t->id) {
            return ESP_ERR_NO_MEM;
        }
    }
    uint32_t task = 0;
    char *json = inputs ? cJSON_PrintUnformatted(inputs) : NULL;
    esp_err_t err = inputs && !json ? ESP_ERR_NO_MEM :
                    xz_task_submit(t->owner, session, id, &lua, json ? json : "{}", 0, &task);
    cJSON_free(json);
    if (err != ESP_OK) {
        cJSON_Delete(t->id);
        t->id = NULL;
        xz_chat_tool(t->owner, name, "rejected");
        if (err == ESP_ERR_NOT_FINISHED) {
            char reason[128];
            snprintf(reason, sizeof(reason), "Lua busy with task_id=%" PRIu32 ". New task rejected. Use " XZ_GET_LUA ".", task);
            return tool_result(net, session, id, modern, true, reason);
        }
        return tool_result(net, session, id, modern, true, err == CLAW_LUA_ERR_BUSY ? "Lua runtime busy" : esp_err_to_name(err));
    }
    if (!background) {
        t->kind = XZ_DIRECT;
        t->task = task;
        t->canonical = canonical;
        t->modern_result = modern;
        t->next_poll = 0;
        strlcpy(t->rpc_session, session, sizeof(t->rpc_session));
        t->turn = xz_chat_tool(t->owner, name, "running");
        return ESP_OK;
    }
    // A repeated RPC can refer to an already completed task.
    err = xz_task_get(t->owner, XZ_LUA, task, false, &t->result);
    if (err == ESP_OK) {
        err = task_receipt(t->owner, net, session, id, modern, &t->result, canonical ? XZ_RECEIPT_JOB : XZ_RECEIPT_LEGACY);
        xz_task_detach(t->owner, XZ_LUA, task, err == ESP_OK && t->result.phase == XZ_TASK_RUNNING);
    }
    const char *phase = t->result.phase == XZ_TASK_RUNNING ? "background" : xz_task_phase_name(t->result.phase);
    xz_task_drop_payload(&t->result);
    xz_chat_tool(t->owner, name, err == ESP_OK ? phase : "undelivered");
    return err;
}

static esp_err_t call(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id, const cJSON *params, bool modern, const xz_script_t *script, const char *source, bool wrapper)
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
    if (t->hinted_task && strcmp(name, t->hinted_kind == XZ_AGENT ? XZ_GET_AGENT : XZ_GET_LUA)) {
        return tool_result(net, session, id, modern, true, t->hinted_kind == XZ_AGENT ?
                           "Device notice only. Use " XZ_GET_AGENT "." : "Device notice only. Use " XZ_GET_LUA ".");
    }
    if (script || wrapper) {
        return start_lua(t, net, session, id, modern, name, args, script, source, wrapper);
    }
    if (!strcmp(name, XZ_AGENT_SESSIONS) || (t->owner->apps && !strcmp(name, t->owner->app_tool_name)) ||
            !strcmp(name, XZ_GET_AGENT) || !strcmp(name, XZ_CANCEL_AGENT) ||
            !strcmp(name, XZ_GET_LUA) || !strcmp(name, XZ_CANCEL_LUA) ||
            !strcmp(name, XZ_LUA_JOBS) || !strcmp(name, XZ_LUA_STOP)) {
        return start_command(t, net, session, id, modern, name, args);
    }
    if (strcmp(name, XZ_ASK_AGENT)) {
        return rpc_error(net, session, id, -32602, "Unknown tool");
    }
    const char *text = xz_string(args, "text");
    const cJSON *target = cJSON_GetObjectItemCaseSensitive(args, "claw_session_id");
    uint32_t sid = 0;
    if (!text || !text[strspn(text, " \t\r\n")] || strlen(text) >= XZ_TOOL_RESULT_BYTES ||
            claw_im_session_command_matches(text) || cJSON_GetArraySize(args) != 1 + !!target ||
            (target && !xz_uint(target, 1, &sid))) {
        return rpc_error(net, session, id, -32602, "Expected text and optional positive claw_session_id. Use agent_sessions for session commands.");
    }
    // MCP can precede hello. Answer on the initiating envelope even if hello arrives first.
    strlcpy(t->rpc_session, session, sizeof(t->rpc_session));
    t->id = cJSON_Duplicate(id, true);
    t->modern_result = modern;
    if (!t->id) {
        return ESP_ERR_NO_MEM;
    }
    t->kind = XZ_AGENT;
    t->canonical = false;
    t->agent_yield_us = esp_timer_get_time() + XZ_AGENT_INLINE_MS * 1000LL;
    t->next_poll = 0;
    esp_err_t err = xz_task_submit(t->owner, session, id, NULL, text, sid, &t->task);
    if (err == ESP_ERR_NOT_FINISHED) {
        err = xz_task_get(t->owner, XZ_AGENT, t->task, false, &t->result);
        finish(t, false, "rejected");
        xz_chat_tool(t->owner, name, "rejected");
        if (err != ESP_OK) {
            return err;
        }
        t->result.phase = XZ_TASK_BUSY;
        t->result.request_id = 0;
        (void)xz_task_set_text(&t->result, "Agent busy. New input rejected. Use get_agent_result for this task.");
        err = task_receipt(t->owner, net, session, id, modern, &t->result, XZ_RECEIPT_LEGACY);
        xz_task_drop_payload(&t->result);
        return err;
    }
    if (err != ESP_OK) {
        xz_chat_tool(t->owner, name, "rejected");
        finish(t, true, "rejected");
        return tool_result(net, session, id, modern, true, esp_err_to_name(err));
    }
    t->turn = xz_chat_tool(t->owner, name, "running");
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
        xz_script_t *script;
        char *source;
        esp_err_t err = xz_script_open(owner, name, &script, &source);
        bool wrapper = name && !script && (!strcmp(name, XZ_RUN_LUA) || !strcmp(name, XZ_LUA_EXEC) || !strcmp(name, XZ_LUA_RUN));
        if (wrapper && err == ESP_OK) {
            const char *selected = xz_string(cJSON_GetObjectItemCaseSensitive(params, "arguments"), "script");
            err = xz_script_open(owner, selected, &script, &source);
        }
        err = err == ESP_OK ? call(t, net, session, id, params, modern, script, source, wrapper) :
              tool_result(net, session, id, modern, true, "Could not load the published Lua script");
        // Router admission owns a copy of the selected version.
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
    t->hinted_kind = XZ_AGENT;
    uint32_t task = xz_task_take_hint(t->owner, t->hinted_kind, session);
    if (!task) {
        t->hinted_kind = XZ_LUA;
        task = xz_task_take_hint(t->owner, t->hinted_kind, session);
    }
    if (!task) {
        return;
    }
    snprintf(t->hint, sizeof(t->hint), "%s %" PRIu32, t->hinted_kind == XZ_AGENT ? XZ_AGENT_HINT : XZ_LUA_HINT, task);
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
        if (t->hinted_kind == XZ_AGENT) {
            t->owner->status.agent_hint_id = task;
            t->owner->status.agent_hint_read = false;
        }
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
    if (t->command[0]) {
        return poll_command(t, net);
    }
    int64_t now = esp_timer_get_time();
    if (now < t->next_poll) {
        return ESP_OK;
    }
    t->next_poll = now + XZ_JOB_POLL_US;
    esp_err_t err = xz_task_get(t->owner, t->kind, t->task, false, &t->result);
    if (err == ESP_ERR_NOT_FOUND && t->kind == XZ_DIRECT) {
        // A duplicate direct RPC may refer to a job that yielded earlier.
        t->kind = XZ_LUA;
        err = xz_task_get(t->owner, t->kind, t->task, false, &t->result);
    }
    if (err != ESP_OK) {
        return err;
    }
    bool agent = t->kind == XZ_AGENT;
    xz_task_phase_t phase = t->result.phase;
    bool pending = phase == XZ_TASK_RUNNING || phase == XZ_TASK_CANCELLING;
    if (pending && !t->result.detached) {
        if (agent) {
            if (!t->result.claw_session_id || (now < t->agent_yield_us && !t->result.request_id)) {
                return ESP_OK;
            }
        } else {
            if (!t->result.yield_at_us || now < t->result.yield_at_us || !xz_lua_try_yield(t->owner, t->task)) {
                return ESP_OK;
            }
            t->kind = XZ_LUA;
        }
    }
    if (!agent && !pending && !t->canonical && !t->result.detached && !t->result.delivery_error) {
        // Preserve the raw value of a synchronous call by registered name.
        err = tool_result(net, t->rpc_session, t->id, t->modern_result, phase != XZ_TASK_DONE, xz_task_text(&t->result));
    } else {
        bool execution = t->canonical || (t->kind == XZ_DIRECT && t->result.delivery_error);
        err = task_receipt(t->owner, net, t->rpc_session, t->id, t->modern_result, &t->result,
                           execution ? XZ_RECEIPT_EXEC : XZ_RECEIPT_LEGACY);
    }
    if (pending || (agent && err != ESP_OK)) {
        xz_task_detach(t->owner, t->kind, t->task, err == ESP_OK && phase == XZ_TASK_RUNNING);
    } else if (err == ESP_OK) {
        xz_task_dismiss_hint(t->owner, t->kind, t->task);
    }
    finish(t, false, err != ESP_OK ? "undelivered" : pending ? "background" : xz_task_phase_name(phase));
    return err;
}
