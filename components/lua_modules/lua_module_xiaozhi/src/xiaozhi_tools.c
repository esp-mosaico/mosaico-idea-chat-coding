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
#include "claw_json.h"
#include "esp_timer.h"
#include "esp_app_desc.h"

// Router rules use these command keys independently of the public MCP action names.
#define XZ_ROUTE_SESSIONS "agent_sessions"
#define XZ_ROUTE_GET_RESULT "get_agent_result"
#define XZ_ROUTE_CANCEL_TASK "cancel_agent_task"
#define XZ_COMMAND_TIMEOUT_MS 10000
#define XZ_AGENT_POLL_US 100000
#define XZ_LEGACY_VERSION "2024-11-05"
#define XZ_MODERN_VERSION "2026-07-28"

// One voice worker owns this bounded replay window for one conversation generation.
// Receipts keep references to sealed values, never a second encoded task result.
#define XZ_RPC_HISTORY (3 * XZ_TASK_HISTORY)
#define XZ_RPC_ARGUMENT_BUDGET (2 * XZ_WIRE_LIMIT)

typedef struct xz_rpc {
    struct xz_rpc *next;
    cJSON *id;
    char *arguments;
    char session[XZ_SESSION_BYTES], tool[XZ_TOOL_NAME];
    xz_task_result_t receipt;
    claw_result_handle_t reply;
    bool failed, submitted;
} xz_rpc_t;

static void free_rpc(xz_rpc_t *rpc)
{
    if (rpc) {
        cJSON_Delete(rpc->id);
        free(rpc->arguments);
        xz_task_drop_payload(&rpc->receipt);
        claw_result_release(rpc->reply);
        free(rpc);
    }
}

struct xz_tools {
    xz_rpc_t *history, *pending;
    claw_xiaozhi_handle_t owner;
    const cJSON *id; // Borrowed from the current replay entry through finish().
    const char *rpc_session;
    claw_execution_context_t ctx;
    char chat[28], correlation[48];
    uint32_t task, turn, hinted_task, control_task;
    const char *command;
    bool owner_control;
    bool dismiss_hint, read_hint, command_failed, task_reply;
    char hint[sizeof(XZ_AGENT_HINT " 4294967295")];
    int64_t next_poll, agent_yield_us;
    bool modern_result;
    xz_task_result_t result;
};

esp_err_t xz_tools_open(claw_xiaozhi_handle_t owner, xz_tools_t *out)
{
    xz_tools_t t = calloc(1, sizeof(*t));
    if (!t) {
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

static bool rpc_active(xz_tools_t t, const xz_rpc_t *entry)
{
    if (!entry->submitted || entry->receipt.phase >= XZ_TASK_DONE) {
        return false;
    }
    xz_task_result_t snap = {0};
    bool active = xz_task_get(t->owner, entry->receipt.id, false, &snap) == ESP_OK && snap.phase < XZ_TASK_DONE;
    xz_task_drop_payload(&snap);
    return active;
}

static void remember(xz_tools_t t)
{
    xz_rpc_t *entry = t->pending;
    t->pending = NULL;
    entry->next = t->history;
    t->history = entry;
    size_t count = 1, bytes = strlen(entry->arguments) + 1;
    // Repeated status queries must not evict the admission of a live task.
    for (xz_rpc_t **link = &entry->next; *link;) {
        xz_rpc_t *r = *link;
        bytes += strlen(r->arguments) + 1;
        if ((++count > XZ_RPC_HISTORY || bytes > XZ_RPC_ARGUMENT_BUDGET) && !rpc_active(t, r)) {
            *link = r->next;
            free_rpc(r);
        } else {
            link = &r->next;
        }
    }
}

static void remember_task(xz_tools_t t)
{
    t->pending->submitted = !t->command;
    t->pending->receipt = t->result;
    t->pending->receipt.payload = claw_result_retain(t->result.payload);
    remember(t);
}

static void finish(xz_tools_t t, bool cancel, const char *phase)
{
    if (t->turn) {
        xz_chat_complete(t->owner, t->turn, phase);
        t->turn = 0;
    }
    if (t->command) {
        if (cancel) {
            (void)claw_event_router_cancel_event(t->owner->router, t->correlation, &t->ctx);
        }
        t->command = NULL;
        t->dismiss_hint = t->read_hint = t->command_failed = t->task_reply = false;
    }
    if (cancel && t->pending) {
        // A cancelled operation may have been admitted before cancellation.
        remember(t);
    }
    xz_task_drop_payload(&t->result);
    t->task = 0;
    t->id = NULL;
    t->rpc_session = NULL;
}

static void release_call(xz_tools_t t)
{
    // The peer stopped waiting for this RPC. An accepted Agent job outlives it.
    bool agent = t->task != 0;
    if (agent) {
        xz_task_detach(t->owner, t->task, false);
        if (xz_task_get(t->owner, t->task, false, &t->result) == ESP_OK) {
            remember_task(t);
        } else {
            remember(t);
        }
    }
    finish(t, !agent, agent ? "background" : "cancelled");
}

void xz_tools_close(xz_tools_t t)
{
    if (t) {
        release_call(t);
        free_rpc(t->pending);
        while (t->history) {
            xz_rpc_t *next = t->history->next;
            free_rpc(t->history);
            t->history = next;
        }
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

static esp_err_t task_json(claw_xiaozhi_handle_t owner, const xz_task_result_t *task,
                           char **json, bool *failed)
{
    cJSON *body = cJSON_CreateObject();
    const char *text = xz_task_text(task);
    const char *status = xz_task_phase_name(task->phase);
    bool ok = cJSON_AddNumberToObject(body, "task_id", task->id) &&
              cJSON_AddStringToObject(body, "status", task->request_id ? "needs_approval" : status);
    if (ok) {
        char current[CLAW_XIAOZHI_TITLE_BYTES];
        const char *title = owner->channel.title && task->claw_session_id &&
                            owner->channel.title(owner->channel.ctx, task->claw_session_id, current, sizeof(current)) ?
                            current : task->title;
        ok = (task->claw_session_id ? cJSON_AddNumberToObject(body, "claw_session_id", task->claw_session_id) :
              cJSON_AddNullToObject(body, "claw_session_id")) && cJSON_AddStringToObject(body, "title", title) &&
             cJSON_AddStringToObject(body, "result", task->delivery_error ? "" : text) &&
             (!task->session_error || cJSON_AddStringToObject(body, "session_error", task->session_error));
    }
    if (task->phase == XZ_TASK_FAILED || task->phase == XZ_TASK_TIMEOUT || task->phase == XZ_TASK_BUSY) {
        const char *failure = task->phase == XZ_TASK_FAILED ? "agent_failed" : status;
        ok = ok && cJSON_AddStringToObject(body, "execution_error", failure);
    }
    if (task->request_id) {
        ok = ok && cJSON_AddNumberToObject(body, "request_id", task->request_id) &&
             cJSON_AddStringToObject(body, "tool", task->approval_tool) &&
             cJSON_AddStringToObject(body, "message", "需要在设备端确认权限。语音无法批准，请勿通过 agent 的 ask 操作发送确认。");
    } else if (task->phase == XZ_TASK_PENDING) {
        ok = ok && cJSON_AddStringToObject(body, "message",
                                           "任务已登记，正在等待 Claw 接纳。请用 get_result 查询任务编号，勿重复提交。");
    } else if (task->phase == XZ_TASK_RUNNING) {
        ok = ok && cJSON_AddStringToObject(body, "message",
                                           "请简短告知用户后台处理中，可追问进度，勿承诺自动播报。收到 " XZ_AGENT_HINT " N 或用户追问时，"
                                           "调用 agent 的 get_result 查询该编号，按状态和结果播报。勿重复提交或猜测结果。");
    } else if (task->delivery_error) {
        ok = ok && cJSON_AddStringToObject(body, "delivery_error", task->delivery_error) &&
             cJSON_AddStringToObject(body, "message", "执行状态见 status，结果无法通过语音返回，请勿重复执行。");
    }
    *failed = task->phase == XZ_TASK_FAILED || task->phase == XZ_TASK_BUSY ||
              task->phase == XZ_TASK_TIMEOUT || task->phase == XZ_TASK_UNKNOWN;
    esp_err_t err = ok ? encode(json, body) : ESP_ERR_NO_MEM;
    cJSON_Delete(body);
    return err;
}

static esp_err_t task_receipt(claw_xiaozhi_handle_t owner, xz_transport_t net, const char *session, const cJSON *id, bool modern,
                              const xz_task_result_t *task)
{
    char *json = NULL;
    bool failed = false;
    esp_err_t err = task_json(owner, task, &json, &failed);
    if (err == ESP_OK) {
        err = tool_result(net, session, id, modern, failed, json);
    }
    cJSON_free(json);
    return err;
}

// Validate each public action before a Router rule or native handler can act.
typedef struct {
    const char *key;
    const char *session_action;
    uint32_t task_id;
} xz_command_t;

static const char *agent_command(const char *action, const cJSON *args, xz_command_t *out)
{
    int count = cJSON_GetArraySize(args);
    if (!strcmp(action, XZ_AGENT_GET_RESULT) || !strcmp(action, XZ_AGENT_CANCEL_TASK)) {
        bool cancel = !strcmp(action, XZ_AGENT_CANCEL_TASK);
        const cJSON *number = cJSON_GetObjectItemCaseSensitive(args, "task_id");
        if (count != 1 + !!number || (cancel && !number) ||
                (number && (!xz_uint(number, 1, &out->task_id) || out->task_id > INT32_MAX))) {
            return "Expected only task_id, a positive integer required for cancel_task";
        }
        out->key = cancel ? XZ_ROUTE_CANCEL_TASK : XZ_ROUTE_GET_RESULT;
        return NULL;
    }
    out->key = XZ_ROUTE_SESSIONS;
    uint32_t number;
    if (!strcmp(action, XZ_AGENT_LIST_SESSIONS)) {
        const char *query = xz_string(args, "query");
        const cJSON *cursor = cJSON_GetObjectItemCaseSensitive(args, "cursor");
        if (count != 1 + !!query + !!cursor || (query && strlen(query) >= CLAW_XIAOZHI_TITLE_BYTES) ||
                (cursor && !xz_uint(cursor, 0, &number))) {
            return "list_sessions accepts optional query and nonnegative integer cursor";
        }
        out->session_action = "list";
    } else if (!strcmp(action, XZ_AGENT_CREATE_SESSION)) {
        const char *title = xz_string(args, "title");
        if (count != 1 + !!title || (title && (!title[strspn(title, " \t\r\n")] || strlen(title) >= CLAW_XIAOZHI_TITLE_BYTES))) {
            return "create_session accepts only an optional nonempty title";
        }
        out->session_action = "create";
    } else if (!strcmp(action, XZ_AGENT_SELECT_SESSION)) {
        if (count != 2 || !xz_uint(cJSON_GetObjectItemCaseSensitive(args, "claw_session_id"), 1, &number)) {
            return "select_session requires only a positive integer claw_session_id";
        }
        out->session_action = "select";
    } else {
        return "Unknown agent action";
    }
    return NULL;
}

// Keep the public arguments intact for replay. Only the Router sees the
// session service's short verbs or the task controls' bare task_id.
static char *command_payload(const xz_command_t *command, const cJSON *args)
{
    cJSON *payload = cJSON_Duplicate(args, true);
    if (!payload) {
        return NULL;
    }
    if (command->session_action) {
        if (!cJSON_SetValuestring(cJSON_GetObjectItemCaseSensitive(payload, "action"), command->session_action)) {
            cJSON_Delete(payload);
            return NULL;
        }
    } else {
        cJSON_DeleteItemFromObjectCaseSensitive(payload, "action");
    }
    char *json = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);
    return json;
}

// Only a Router-selected command can inspect or interrupt a retained task.
static esp_err_t serve_control(void *arg, char **json)
{
    xz_tools_t t = arg;
    bool cancel = !strcmp(t->command, XZ_ROUTE_CANCEL_TASK);
    esp_err_t err = xz_task_get(t->owner, t->control_task, cancel, &t->result);
    if (err != ESP_OK) {
        return command_error(json, ESP_FAIL, err == ESP_ERR_NOT_FOUND ?
                             "Task not found or no longer retained. Do not resubmit." : esp_err_to_name(err));
    }
    t->task_reply = true;
    t->dismiss_hint = cancel || t->result.phase >= XZ_TASK_DONE;
    t->read_hint = !cancel && t->hinted_task == t->result.id;
    return task_json(t->owner, &t->result, json, &t->command_failed);
}

static esp_err_t start_command(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                               bool modern, const xz_command_t *command, const cJSON *args)
{
    bool apps = !strcmp(command->key, XZ_APPS_TOOL);
    bool sessions = !strcmp(command->key, XZ_ROUTE_SESSIONS);
    char *payload = apps ? NULL : command_payload(command, args);
    if (!apps && !payload) {
        return ESP_ERR_NO_MEM;
    }
    t->id = t->pending->id;
    t->owner_control = !apps && !sessions;
    t->command = command->key;
    t->control_task = t->hinted_task ? t->hinted_task : command->task_id;
    t->rpc_session = t->pending->session;
    t->modern_result = modern;
    snprintf(t->correlation, sizeof(t->correlation), "voice-cmd-%016" PRIx64, (uint64_t)esp_timer_get_time());
    const claw_router_responder_t responder = {
        .command = t->owner_control, .timeout_ms = XZ_COMMAND_TIMEOUT_MS,
        .native = apps ? t->owner->apps : sessions ? t->owner->channel.sessions : NULL,
        .native_ctx = apps ? t->owner->apps_ctx : sessions ? t->owner->channel.ctx : NULL
    };
    claw_event_t event = {
        .source = "xiaozhi", .source_channel = "xiaozhi", .event_type = "tool",
        .content_type = "application/json", .payload_json = apps ? t->pending->arguments : payload
    };
    _Static_assert(sizeof(event.message_id) >= XZ_TOOL_NAME && sizeof(event.chat_id) >= sizeof(t->chat) &&
                   sizeof(event.event_id) >= sizeof(t->correlation) && sizeof(event.correlation_id) >= sizeof(t->correlation),
                   "Voice command identifiers must fit the Router envelope");
    strlcpy(event.message_id, command->key, sizeof(event.message_id));
    strlcpy(event.event_id, t->correlation, sizeof(event.event_id));
    strlcpy(event.chat_id, t->chat, sizeof(event.chat_id));
    strlcpy(event.correlation_id, t->correlation, sizeof(event.correlation_id));
    esp_err_t err = claw_event_router_request_bound(t->owner->router, &event, &t->ctx, &responder, NULL, NULL);
    cJSON_free(payload);
    if (err != ESP_OK) {
        finish(t, false, "rejected");
        return tool_result(net, session, id, modern, true, esp_err_to_name(err));
    }
    return ESP_OK;
}

static esp_err_t reply_command(xz_transport_t net, const char *session, const cJSON *id, bool modern,
                               const xz_rpc_t *record)
{
    claw_result_handle_t result = record->reply;
    if (result && claw_result_kind(result) == CLAW_RESULT_VALUE) {
        return tool_result(net, session, id, modern, record->failed, claw_result_data(result));
    }
    cJSON *error = result && claw_result_kind(result) == CLAW_RESULT_ERROR ? cJSON_Parse(claw_result_data(result)) : NULL;
    if (xz_string(error, "command_id") && xz_string(error, "delivery_error")) {
        cJSON_Delete(error);
        return tool_result(net, session, id, modern, true, claw_result_data(result));
    }
    const char *code = xz_string(error, "code");
    const char *message = xz_string(error, "message");
    esp_err_t err = code && !strcmp(code, "invalid_params") ?
                    rpc_error(net, session, id, -32602, message ? message : code) :
                    tool_result(net, session, id, modern, true, message ? message : code ? code : "Outcome unavailable. Do not resubmit.");
    cJSON_Delete(error);
    return err;
}

static esp_err_t poll_command(xz_tools_t t, xz_transport_t net)
{
    claw_result_handle_t result = NULL;
    esp_err_t err = claw_event_router_poll_command(t->owner->router, t->correlation, &t->ctx, t->owner_control ? serve_control : NULL, t, &result);
    if (err == ESP_ERR_NOT_FINISHED) {
        return ESP_OK;
    }
    bool value = result && claw_result_kind(result) == CLAW_RESULT_VALUE;
    t->pending->reply = result;
    t->pending->failed = t->command_failed;
    err = reply_command(net, t->rpc_session, t->id, t->modern_result, t->pending);
    if (value && t->task_reply) {
        // Query envelopes are transient. Replay from the same immutable task value.
        claw_result_release(t->pending->reply);
        t->pending->reply = NULL;
        remember_task(t);
    } else {
        remember(t);
    }
    if (err == ESP_OK && value && t->dismiss_hint) {
        xz_task_dismiss_hint(t->owner, t->result.id);
        if (t->read_hint) {
            xSemaphoreTake(t->owner->mutex, portMAX_DELAY);
            t->owner->status.agent_hint_read = true;
            xSemaphoreGive(t->owner->mutex);
        }
    }
    const char *phase = err != ESP_OK ? "undelivered" : value ? "done" : "failed";
    xz_chat_tool(t->owner, !strcmp(t->command, XZ_APPS_TOOL) ? XZ_APPS_TOOL : XZ_AGENT_TOOL, phase);
    finish(t, false, phase);
    return err;
}

// The voice IM channel publishes the prompt through the Router's message rules.
static esp_err_t start_agent(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                             bool modern, const cJSON *args)
{
    const char *text = xz_string(args, "text");
    const cJSON *target = cJSON_GetObjectItemCaseSensitive(args, "claw_session_id");
    uint32_t sid = 0;
    if (!text || !text[strspn(text, " \t\r\n")] || strlen(text) >= XZ_TOOL_RESULT_BYTES ||
            t->owner->channel.is_command(text) || cJSON_GetArraySize(args) != 2 + !!target ||
            (target && !xz_uint(target, 1, &sid))) {
        return rpc_error(net, session, id, -32602, "ask requires text and accepts an optional positive claw_session_id. Use session actions for session commands.");
    }
    // MCP can precede hello. Answer on the initiating envelope even if hello arrives first.
    t->rpc_session = t->pending->session;
    t->id = t->pending->id;
    t->modern_result = modern;
    t->agent_yield_us = esp_timer_get_time() + XZ_AGENT_INLINE_MS * 1000LL;
    t->next_poll = 0;
    esp_err_t err = xz_task_submit(t->owner, session, text, sid, &t->task);
    if (err == ESP_ERR_NOT_FINISHED) {
        err = xz_task_get(t->owner, t->task, false, &t->result);
        finish(t, false, "rejected");
        xz_chat_tool(t->owner, XZ_AGENT_TOOL, "rejected");
        if (err != ESP_OK) {
            return err;
        }
        t->result.phase = XZ_TASK_BUSY;
        t->result.request_id = 0;
        (void)xz_task_set_text(&t->result, "Agent busy. New input rejected. Use agent action get_result for this task.");
        err = task_receipt(t->owner, net, session, id, modern, &t->result);
        xz_task_drop_payload(&t->result);
        return err;
    }
    if (err != ESP_OK) {
        xz_chat_tool(t->owner, XZ_AGENT_TOOL, "rejected");
        finish(t, false, "rejected");
        return tool_result(net, session, id, modern, true, esp_err_to_name(err));
    }
    t->turn = xz_chat_tool(t->owner, XZ_AGENT_TOOL, "running");
    return ESP_OK;
}

static esp_err_t dispatch_call(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *id,
                               const cJSON *params, bool modern)
{
#if CONFIG_APP_XIAOZHI_EVAL
    // Fail closed before validation, task submission, App dispatch or a router fallback.
    char *reply = NULL;
    bool failed = false;
    esp_err_t mock_err = xz_eval_call(&t->owner->eval, id, params, &reply, &failed);
    if (mock_err == ESP_OK) {
        mock_err = tool_result(net, session, id, modern, failed, reply ? reply : "{\"mock\":true}");
    }
    cJSON_free(reply);
    return mock_err;
#endif
    const char *name = xz_string(params, "name");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
    if (!name || !*name || strlen(name) >= XZ_TOOL_NAME || strlen(session) >= XZ_SESSION_BYTES ||
            !claw_json_tree_valid(params) || (args && !cJSON_IsObject(args))) {
        return rpc_error(net, session, id, -32602, "Invalid tool arguments");
    }
    if (!xz_tool_available(t->owner, name, strlen(name))) {
        return rpc_error(net, session, id, -32602, "Unknown tool");
    }
    bool agent = !strcmp(name, XZ_AGENT_TOOL);
    const char *action = xz_string(args, "action");
    if (agent && !action) {
        return rpc_error(net, session, id, -32602, "agent requires an action");
    }
    bool ask = agent && !strcmp(action, XZ_AGENT_ASK);
    xz_command_t command = {.key = XZ_APPS_TOOL};
    if (agent && !ask) {
        const char *error = agent_command(action, args, &command);
        if (error) {
            return rpc_error(net, session, id, -32602, error);
        }
    }
    if (t->hinted_task && (!agent || strcmp(action, XZ_AGENT_GET_RESULT) ||
                           (command.task_id && command.task_id != t->hinted_task))) {
        return tool_result(net, session, id, modern, true, "Device notice only. Use agent action get_result for the indicated task.");
    }
    for (xz_rpc_t *r = t->pending ? t->pending : t->history; r; r = r == t->pending ? t->history : r->next) {
        if (strcmp(session, r->session) || !xz_same_id(r->id, id)) {
            continue;
        }
        cJSON *previous = cJSON_Parse(r->arguments);
        bool same = previous && !strcmp(name, r->tool) && (args ?
                                                           cJSON_GetArraySize(previous) == cJSON_GetArraySize(args) && cJSON_Compare(previous, args, true) :
                                                           !previous->child);
        cJSON_Delete(previous);
        if (!same) {
            return rpc_error(net, session, id, -32602, "Request ID already used with different arguments");
        }
        if (r == t->pending) {
            return ESP_OK;
        }
        if (!r->receipt.id) {
            return reply_command(net, session, id, modern, r);
        }
        return task_receipt(t->owner, net, session, id, modern, &r->receipt);
    }
    if (t->pending) {
        return tool_result(net, session, id, modern, true, "Another device tool call is running");
    }
    xz_rpc_t *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        return ESP_ERR_NO_MEM;
    }
    entry->arguments = args ? cJSON_PrintUnformatted(args) : strdup("{}");
    entry->id = cJSON_Duplicate(id, true);
    if (!entry->arguments || !entry->id) {
        free_rpc(entry);
        return ESP_ERR_NO_MEM;
    }
    strlcpy(entry->session, session, sizeof(entry->session));
    strlcpy(entry->tool, name, sizeof(entry->tool));
    t->pending = entry;
    xz_task_drop_payload(&t->result);
    t->result = (xz_task_result_t) {
        0
    };
    esp_err_t err = ask ? start_agent(t, net, session, id, modern, args) :
                    start_command(t, net, session, id, modern, &command, args);
    if (!t->id) {
        free_rpc(t->pending);
        t->pending = NULL;
    }
    return err;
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
        return dispatch_call(t, net, session, id, params, modern);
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
    uint32_t task = xz_task_take_hint(t->owner, session);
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
    if (t->command) {
        return poll_command(t, net);
    }
    int64_t now = esp_timer_get_time();
    if (now < t->next_poll) {
        return ESP_OK;
    }
    t->next_poll = now + XZ_AGENT_POLL_US;
    esp_err_t err = xz_task_get(t->owner, t->task, false, &t->result);
    if (err != ESP_OK) {
        return err;
    }
    xz_task_phase_t phase = t->result.phase;
    // The inline deadline belongs to this RPC, independent of Agent admission or catalog I/O.
    bool pending = phase < XZ_TASK_DONE;
    if (pending && !t->result.detached && now < t->agent_yield_us && !t->result.request_id) {
        return ESP_OK;
    }
    remember_task(t);
    err = task_receipt(t->owner, net, t->rpc_session, t->id, t->modern_result, &t->result);
    if (pending || err != ESP_OK) {
        xz_task_detach(t->owner, t->task, err == ESP_OK && phase != XZ_TASK_CANCELLING);
    } else if (err == ESP_OK) {
        xz_task_dismiss_hint(t->owner, t->task);
    }
    finish(t, false, err != ESP_OK ? "undelivered" : pending ? "background" : xz_task_phase_name(phase));
    return err;
}
