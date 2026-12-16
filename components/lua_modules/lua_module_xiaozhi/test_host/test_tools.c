/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "esp_timer.h"
#include "lua_module_app.h"
#include "lua_module_xiaozhi.h"
#include "xiaozhi_internal.h"
#include "voice_agent_fixture.h"
#include "xiaozhi_quiet.h"

#define WAIT_MS 5000
#define member cJSON_GetObjectItemCaseSensitive

// Advance past the native deadline on either side of the inbox handoff.
// The sender still owns the commands lock at the first injection point.
static atomic_bool expire_inbox, hold_consumed;
#define APP_LATE_US (11LL * 1000000)
esp_err_t __real_claw_lua_ipc_send_typed(claw_lua_ipc_handle_t e, const void *type, const void *data, size_t len);
esp_err_t __wrap_claw_lua_ipc_send_typed(claw_lua_ipc_handle_t e, const void *type, const void *data, size_t len)
{
    esp_err_t err = __real_claw_lua_ipc_send_typed(e, type, data, len);
    if (err == ESP_OK && atomic_exchange(&expire_inbox, false)) {
        host_advance_time(APP_LATE_US);
    }
    return err;
}

esp_err_t __real_claw_app_service_receive_command(claw_app_service_handle_t h, claw_lua_ipc_handle_t e,
                                                  char *buffer, size_t cap, size_t *len);
esp_err_t __wrap_claw_app_service_receive_command(claw_app_service_handle_t h, claw_lua_ipc_handle_t e,
                                                  char *buffer, size_t cap, size_t *len)
{
    esp_err_t err = __real_claw_app_service_receive_command(h, e, buffer, cap, len);
    if (err == ESP_OK && atomic_load(&hold_consumed)) {
        host_advance_time(APP_LATE_US);
        while (atomic_load(&hold_consumed)) {
            usleep(1000);
        }
    }
    return err;
}

void test_voice_worker(claw_xiaozhi_handle_t s, xz_transport_t net);

struct xz_transport {
    app_voice_config_t bridge;
    cJSON *reply;
    size_t sends;
    bool drop;
};

esp_err_t xz_transport_json(xz_transport_t net, const cJSON *root)
{
    ++net->sends;
    if (net->drop) {
        return ESP_FAIL;
    }
    char *wire = cJSON_PrintUnformatted(root);
    assert(wire && strlen(wire) <= XZ_WIRE_LIMIT);
    cJSON_Delete(net->reply);
    net->reply = cJSON_Parse(wire);
    cJSON_free(wire);
    assert(net->reply);
    return ESP_OK;
}

static void run_config(claw_lua_runtime_handle_t runtime, claw_execution_source_t source, const char *code)
{
    claw_execution_context_t ctx = {.source = source, .principal = "test", .session_id = 1};
    claw_lua_request_t req = {.code = code};
    claw_lua_job_id_t id;
    assert(claw_lua_runtime_submit(runtime, &req, &ctx, id) == ESP_OK);
    claw_lua_job_snapshot_t snap;
    assert(claw_lua_runtime_wait(runtime, id, &ctx, WAIT_MS, &snap) == ESP_OK);
    assert(snap.status == CLAW_LUA_JOB_DONE);
    claw_lua_runtime_snapshot_free(&snap);
}

static const cJSON *tool(const cJSON *list, const char *name)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, list) {
        if (!strcmp(xz_string(it, "name"), name)) {
            return it;
        }
    }
    abort();
}

static void discovery(claw_xiaozhi_handle_t s, xz_transport_t net)
{
    cJSON *idle = cJSON_Parse("{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}");
    assert(xz_tools_discovery(s, net, idle) == ESP_OK);
    const cJSON *list = member(member(member(net->reply, "payload"), "result"), "tools");
    const cJSON *schema = member(tool(list, "agent"), "inputSchema");
    const cJSON *properties = member(schema, "properties");
    const cJSON *actions = member(member(properties, "action"), "enum");
    const cJSON *required = member(schema, "required");
    assert(cJSON_GetArraySize(required) == 1 && !strcmp(cJSON_GetArrayItem(required, 0)->valuestring, "action"));
    assert(cJSON_IsFalse(member(schema, "additionalProperties")));
    assert(member(properties, "text") && member(properties, "task_id") && member(properties, "claw_session_id") &&
           member(properties, "query") && member(properties, "cursor") && member(properties, "title"));
    const char *expected[] = {"ask", "get_result", "cancel_task", "list_sessions", "create_session", "select_session"};
    assert(cJSON_GetArraySize(actions) == (int)(sizeof(expected) / sizeof(expected[0])));
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        bool found = false;
        const cJSON *entry;
        cJSON_ArrayForEach(entry, actions) {
            found |= !strcmp(entry->valuestring, expected[i]);
        }
        assert(found);
    }
    assert(cJSON_GetArraySize(list) == (s->apps ? 2 : 1));
    if (s->apps) {
        const cJSON *apps = member(tool(list, "apps"), "inputSchema");
        const cJSON *verbs = member(member(member(apps, "properties"), "action"), "enum");
        assert(cJSON_GetArraySize(verbs) == 7 && !member(member(apps, "properties"), "path"));
    }
    assert(!member(member(member(net->reply, "payload"), "result"), "nextCursor"));
    cJSON_Delete(net->reply);
    net->reply = NULL;
    cJSON_SetValuestring(member(member(idle, "payload"), "method"), "tools/call");
    assert(xz_tools_discovery(s, net, idle) == ESP_OK && !net->reply);
    cJSON_Delete(idle);
}

static void begin_call(xz_tools_t t, xz_transport_t net, int id, const char *name, const char *args)
{
    cJSON_Delete(net->reply);
    net->reply = NULL;
    cJSON *rpc = cJSON_CreateObject();
    cJSON_AddStringToObject(rpc, "jsonrpc", "2.0");
    cJSON_AddStringToObject(rpc, "method", "tools/call");
    cJSON_AddNumberToObject(rpc, "id", id);
    cJSON *params = cJSON_AddObjectToObject(rpc, "params");
    cJSON_AddStringToObject(params, "name", name);
    assert(cJSON_AddItemToObject(params, "arguments", cJSON_Parse(args)));
    assert(xz_tools_message(t, net, "voice", rpc) == ESP_OK);
    cJSON_Delete(rpc);
}

static cJSON *call(xz_tools_t t, xz_transport_t net, int id, const char *name, const char *args)
{
    begin_call(t, net, id, name, args);
    while (!net->reply) {
        assert(xz_tools_poll(t, net) == ESP_OK);
        usleep(1000);
    }
    cJSON *payload = member(net->reply, "payload");
    assert(member(payload, "id")->valueint == id);
    return payload;
}

static cJSON *task_call(xz_tools_t t, xz_transport_t net, int id, const char *action, int task)
{
    char args[80];
    int length = snprintf(args, sizeof(args), "{\"action\":\"%s\",\"task_id\":%d}", action, task);
    assert(length > 0 && (size_t)length < sizeof(args));
    return call(t, net, id, "agent", args);
}

static const char *answer(const cJSON *rpc)
{
    const cJSON *body = member(rpc, "result");
    if (!cJSON_IsFalse(member(body, "isError"))) {
        char *error = cJSON_PrintUnformatted(rpc);
        fprintf(stderr, "Unexpected MCP response %s\n", error);
        cJSON_free(error);
        abort();
    }
    return xz_string(cJSON_GetArrayItem(member(body, "content"), 0), "text");
}

static int receipt(const cJSON *rpc, const char *phase)
{
    cJSON *body = cJSON_Parse(answer(rpc));
    assert(body && (!phase || !strcmp(xz_string(body, "status"), phase)));
    int id = member(body, "task_id")->valueint;
    assert(id > 0);
    cJSON_Delete(body);
    return id;
}

static void wait_task(claw_xiaozhi_handle_t s, uint32_t id, xz_task_phase_t phase)
{
    xz_task_result_t snap = {0};
    do {
        usleep(1000);
        assert(xz_task_get(s, id, false, &snap) == ESP_OK);
    } while (snap.phase < XZ_TASK_DONE);
    if (snap.phase != phase) {
        fprintf(stderr, "task %u: expected %s, got %s: %s\n", id, xz_task_phase_name(phase),
                xz_task_phase_name(snap.phase), xz_task_text(&snap));
    }
    xz_task_drop_payload(&snap);
    assert(snap.phase == phase);
}

static bool frame(xz_quiet_t *q, int16_t amplitude)
{
    int16_t pcm[XZ_INPUT_SAMPLES];
    for (size_t i = 0; i < XZ_INPUT_SAMPLES; ++i) {
        pcm[i] = 1000 + ((i % 2) ? amplitude : -amplitude);
    }
    return xz_quiet_frame(q, pcm);
}

static void quiet_window(void)
{
    xz_quiet_t q = {0};
    for (int i = 0; i < XZ_QUIET_FRAMES - 1; ++i) {
        assert(!frame(&q, 0));
    }
    assert(frame(&q, 0)); // DC bias alone is quiet.
    for (int i = 0; i < XZ_QUIET_FRAMES; ++i) {
        assert(!frame(&q, 3000)); // Steady but loud.
    }
    for (int i = 0; i < XZ_QUIET_FRAMES - 1; ++i) {
        assert(!frame(&q, 500));
    }
    assert(frame(&q, 600)); // Steady room noise.
    assert(!frame(&q, 1300)); // A burst defers the hint for a full window.
    for (int i = 0; i < XZ_QUIET_FRAMES - 1; ++i) {
        assert(!frame(&q, 500));
    }
    assert(frame(&q, 500));
}

static int background(claw_xiaozhi_handle_t s, xz_tools_t t, xz_transport_t net, int rpc)
{
    atomic_store(&net->bridge.agent->wait, true);
    int id = receipt(call(t, net, rpc, "agent", "{\"action\":\"ask\",\"text\":\"private result\"}"), "running");
    assert(!xz_task_take_hint(s, "voice"));
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, id, XZ_TASK_DONE);
    return id;
}

static void send_hint(xz_tools_t t, xz_transport_t net)
{
    size_t before = net->sends;
    // A terminal output may precede the worker exit.
    while (net->sends == before) {
        xz_tools_on_quiet(t, net, "voice");
        usleep(1000);
    }
}

static void hints(claw_xiaozhi_handle_t s, xz_transport_t net)
{
    xz_tools_t t;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    xz_chat_begin(s, "request");
    int id = background(s, t, net, 1);
    xz_chat_reply(s, "working");
    assert(!xz_task_take_hint(s, "different"));
    send_hint(t, net);
    char hint[48];
    assert(s->status.agent_hint_id == (uint32_t)id && !s->status.agent_hint_read);
    snprintf(hint, sizeof(hint), XZ_AGENT_HINT " %d", id);
    assert(!strcmp(xz_string(net->reply, "type"), "listen"));
    assert(!strcmp(xz_string(net->reply, "state"), "detect"));
    assert(!strcmp(xz_string(net->reply, "session_id"), "voice"));
    assert(!strcmp(xz_string(net->reply, "text"), hint) && xz_tools_hint_echo(t, hint));
    xz_chat_begin(s, NULL);
    assert(cJSON_IsTrue(member(member(call(t, net, 2, "agent", "{\"action\":\"ask\",\"text\":\"redo\"}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(call(t, net, 3, "agent", "{\"action\":\"get_result\",\"task_id\":999}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(task_call(t, net, 30, "cancel_task", id), "result"), "isError")));
    cJSON *rpc = call(t, net, 4, "agent", "{\"action\":\"get_result\"}");
    assert(receipt(rpc, "done") == id && strstr(answer(rpc), "private result"));
    assert(s->status.agent_hint_read);
    xz_chat_reply(s, "result");
    assert(s->chat->latest == 2 && !strcmp(s->chat->turns[0].reply, "working"));
    assert(!*s->chat->turns[1].user && !strcmp(s->chat->turns[1].reply, "result"));
    assert(!xz_tools_hint_echo(t, "user request"));
    xz_tools_on_listen(t);
    assert(!xz_task_take_hint(s, "voice"));

    id = background(s, t, net, 5);
    net->drop = true;
    send_hint(t, net);
    net->drop = false;
    assert(!xz_task_take_hint(s, "voice"));
    assert(receipt(call(t, net, 6, "agent", "{\"action\":\"get_result\"}"), "done") == id);

    id = background(s, t, net, 7);
    assert(receipt(call(t, net, 8, "agent", "{\"action\":\"get_result\"}"), "done") == id);
    assert(!xz_task_take_hint(s, "voice"));

    id = background(s, t, net, 9);
    host_advance_time(XZ_TASK_HINT_MS * 1000LL);
    assert(!xz_task_take_hint(s, "voice"));
    assert(receipt(call(t, net, 10, "agent", "{\"action\":\"get_result\"}"), "done") == id);

    id = background(s, t, net, 11);
    xz_tools_close(t);
    s->running = false;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    assert(!xz_task_take_hint(s, "voice"));
    assert(receipt(call(t, net, 1, "agent", "{\"action\":\"get_result\"}"), "done") == id);
    assert(!s->status.agent_hint_id && !s->status.agent_hint_read);

    atomic_store(&net->bridge.agent->wait, true);
    id = receipt(call(t, net, 2, "agent", "{\"action\":\"ask\",\"text\":\"cancel me\"}"), "running");
    assert(receipt(task_call(t, net, 3, "cancel_task", id), "cancelling") == id);
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, id, XZ_TASK_CANCELLED);
    assert(!xz_task_take_hint(s, "voice"));

    atomic_store(&net->bridge.agent->wait, true);
    id = receipt(call(t, net, 4, "agent", "{\"action\":\"ask\",\"text\":\"fail\"}"), "running");
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, id, XZ_TASK_FAILED);
    send_hint(t, net);
    assert(!xz_task_take_hint(s, "voice"));
    rpc = task_call(t, net, 5, "get_result", id);
    assert(cJSON_IsTrue(member(member(rpc, "result"), "isError")));
    assert(strstr(xz_string(cJSON_GetArrayItem(member(member(rpc, "result"), "content"), 0), "text"), "failed"));
    xz_tools_close(t);
    s->running = false;
}

static void conversation(claw_xiaozhi_handle_t s, xz_transport_t net)
{
    xz_tools_t t;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    // Cached, unpublished and unavailable tools cannot enter the Router or submit prompts.
    const char *unavailable[] = {
        "lua_exec", "lua_run", "lua_jobs", "lua_stop", "read_device_status", "echo", XZ_APPS_TOOL,
        "ask_agent", "get_agent_result", "cancel_agent_task", "agent_sessions", "desktop_apps"
    };
    for (size_t i = 0; i < sizeof(unavailable) / sizeof(unavailable[0]); ++i) {
        cJSON *rpc = call(t, net, 1, unavailable[i], "{\"action\":\"ask\",\"text\":\"hello\"}");
        assert(member(member(rpc, "error"), "code")->valueint == -32602);
    }
    const char *invalid[] = {
        "{}", "{\"action\":false}", "{\"action\":\"unknown\"}", "{\"action\":\"ask\"}",
        "{\"action\":\"ask\",\"action\":\"list_sessions\",\"text\":\"hello\"}",
        "{\"action\":\"ask\",\"text\":\"hello\",\"task_id\":1}",
        "{\"action\":\"get_result\",\"task_id\":0}", "{\"action\":\"get_result\",\"text\":\"hello\"}",
        "{\"action\":\"cancel_task\"}", "{\"action\":\"cancel_task\",\"claw_session_id\":1}",
        "{\"action\":\"cancel_task\",\"task_id\":1.5}", "{\"action\":\"cancel_task\",\"task_id\":2147483648}",
        "{\"action\":\"list_sessions\",\"query\":false}", "{\"action\":\"list_sessions\",\"cursor\":-1}",
        "{\"action\":\"select_session\"}", "{\"action\":\"select_session\",\"claw_session_id\":0}",
        "{\"action\":\"create_session\",\"title\":\" \"}", "{\"action\":\"create_session\",\"text\":\"oops\"}"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        cJSON *rpc = call(t, net, 2, "agent", invalid[i]);
        assert(member(member(rpc, "error"), "code")->valueint == -32602);
    }
    assert(!s->status.agent_calls);
    const char *prompt = "{\"action\":\"ask\",\"text\":\"hello\"}";
    cJSON *rpc = call(t, net, 5, "agent", prompt);
    int id = receipt(rpc, "done");
    cJSON *hello = cJSON_Parse(answer(rpc));
    assert(!strcmp(xz_string(hello, "result"), "hello") && member(hello, "claw_session_id")->valueint == 1);
    cJSON_Delete(hello);
    assert(receipt(call(t, net, 5, "agent", prompt), "done") == id);
    assert(member(call(t, net, 5, "agent", "{\"action\":\"ask\",\"text\":\"different\"}"), "error"));
    assert(member(call(t, net, 5, "agent", "{\"action\":\"list_sessions\"}"), "error"));
    assert(s->status.agent_calls == 1 && !xz_task_take_hint(s, "voice"));
    xz_tools_close(t);
    s->running = false;
}

static void check_session(cJSON *rpc, unsigned id, const char *title)
{
    cJSON *body = cJSON_Parse(answer(rpc));
    assert(body && cJSON_GetNumberValue(member(body, "claw_session_id")) == id);
    assert(!strcmp(xz_string(body, "title"), title));
    cJSON_Delete(body);
}

static void check_failed(cJSON *rpc, const char *status)
{
    const cJSON *result = member(rpc, "result");
    assert(cJSON_IsTrue(member(result, "isError")));
    cJSON *body = cJSON_Parse(xz_string(cJSON_GetArrayItem(member(result, "content"), 0), "text"));
    assert(body && !strcmp(xz_string(body, "status"), status));
    cJSON_Delete(body);
}

static esp_err_t web_prompt(const claw_event_t *event, void *ctx)
{
    (void)ctx;
    assert(event->session_id == 1 && !strcmp(event->source, "web"));
    assert(!strcmp(event->source_channel, "web") && !strcmp(event->chat_id, "web-ui"));
    return ESP_OK;
}

// Delay the actor acknowledgement past the RPC's inline budget. The task
// already exists, but no client may observe a first-use session until admission.
static void delayed_admission(claw_xiaozhi_handle_t s, xz_tools_t t, xz_transport_t net,
                              int rpc_id, xz_task_phase_t outcome)
{
    struct agent_host_t *agent = net->bridge.agent;
    const char *args = outcome == XZ_TASK_DONE ? "{\"action\":\"ask\",\"text\":\"late success\"}" :
                       "{\"action\":\"ask\",\"text\":\"reject actor\"}";
    unsigned calls = s->status.agent_calls;
    atomic_store(&agent->admission_started, false);
    atomic_store(&agent->hold_admission, true);
    begin_call(t, net, rpc_id, "agent", args);
    while (!atomic_load(&agent->admission_started)) {
        usleep(1000);
    }
    assert(!net->reply);
    host_advance_time(XZ_AGENT_INLINE_MS * 1000LL);
    assert(xz_tools_poll(t, net) == ESP_OK && net->reply);
    cJSON *rpc = member(net->reply, "payload");
    int ticket = receipt(rpc, "pending");
    cJSON *early = cJSON_Parse(answer(rpc));
    assert(cJSON_IsNull(member(early, "claw_session_id")));
    cJSON_Delete(early);
    assert(!net->bridge.sessions->selected);
    assert(receipt(call(t, net, rpc_id, "agent", args), "pending") == ticket);
    assert(calls + 1 == s->status.agent_calls);
    assert(receipt(task_call(t, net, rpc_id + 1, "get_result", ticket), "pending") == ticket);
    if (outcome == XZ_TASK_CANCELLED) {
        assert(receipt(task_call(t, net, rpc_id + 2, "cancel_task", ticket), "cancelling") == ticket);
    }
    uint32_t created = agent->created;
    atomic_store(&agent->wait, outcome == XZ_TASK_DONE);
    atomic_store(&agent->hold_admission, false);
    if (outcome == XZ_TASK_DONE) {
        // Admission has completed, but the stream has not emitted the answer.
        while (atomic_load(&agent->submitted) != created) {
            usleep(1000);
        }
        rpc = task_call(t, net, rpc_id + 2, "get_result", ticket);
        assert(receipt(rpc, "running") == ticket);
        cJSON *running = cJSON_Parse(answer(rpc));
        assert(cJSON_GetNumberValue(member(running, "claw_session_id")) == created);
        cJSON_Delete(running);
        atomic_store(&agent->wait, false);
    }
    wait_task(s, ticket, outcome);
    rpc = task_call(t, net, rpc_id + 3, "get_result", ticket);
    if (outcome == XZ_TASK_DONE) {
        assert(receipt(rpc, "done") == ticket && net->bridge.sessions->selected == created);
        check_session(rpc, created, "late success");
    } else {
        claw_im_session_info_t info;
        assert(!net->bridge.sessions->selected && agent->deleted == created);
        assert(claw_im_catalog_get_by_session_id(net->bridge.catalog, created, &info) == ESP_ERR_NOT_FOUND);
        if (outcome == XZ_TASK_CANCELLED) {
            assert(receipt(rpc, "cancelled") == ticket);
        } else {
            check_failed(rpc, "failed");
        }
    }
    // A retransmission is the original receipt, not a new prompt or a status query.
    assert(receipt(call(t, net, rpc_id, "agent", args), "pending") == ticket);
    assert(calls + 1 == s->status.agent_calls);
}

static void session_flow(claw_xiaozhi_handle_t s, xz_transport_t net)
{
    xz_tools_t t;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    assert(net->bridge.agent->created == 1 && !net->bridge.agent->deleted && net->bridge.agent->cancelled == 1);

    // Web renames and continues a voice session. Either client sees one title.
    claw_im_session_info_t first, web;
    assert(claw_im_catalog_get_by_session_id(net->bridge.catalog, 1, &first) == ESP_OK);
    assert(!strcmp(first.channel, "xiaozhi") && !strcmp(first.title, "private result"));
    assert(claw_im_catalog_rename(net->bridge.catalog, first.id, "窗帘") == ESP_OK);
    assert(claw_im_catalog_submit(net->bridge.catalog, &first, "from Web", "web-1", "browser", 0) == ESP_OK);
    check_session(call(t, net, 1, "agent", "{\"action\":\"get_result\"}"), 1, "窗帘");
    assert(claw_im_catalog_create_chat(net->bridge.catalog, "web", "web-ui", "行程", &web) == ESP_OK);
    cJSON *rpc = call(t, net, 2, "agent", "{\"action\":\"list_sessions\",\"query\":\"窗\"}");
    const char *list = answer(rpc);
    assert(!strstr(list, first.id) && !strstr(list, "chat_id") && !strstr(list, "行程"));
    cJSON *page = cJSON_Parse(list);
    const cJSON *item = cJSON_GetArrayItem(member(page, "sessions"), 0);
    assert(cJSON_IsTrue(member(item, "current")) && !strcmp(xz_string(item, "source"), "xiaozhi"));
    assert(cJSON_IsNull(member(page, "next_cursor")));
    cJSON_Delete(page);

    // A one-off prompt belongs to Web history but returns to voice. Selection
    // can change while it runs. Neither the answer nor a later lookup follows it.
    atomic_store(&net->bridge.agent->wait, true);
    rpc = call(t, net, 3, "agent", "{\"action\":\"ask\",\"text\":\"日期?\",\"claw_session_id\":2}");
    int task = receipt(rpc, "running");
    check_session(rpc, 2, "行程");
    assert(net->bridge.sessions->selected == 1);
    check_failed(call(t, net, 4, "agent", "{\"action\":\"ask\",\"text\":\"busy\"}"), "busy");
    const char *create = "{\"action\":\"create_session\"}";
    check_session(call(t, net, 5, "agent", create), 3, "");
    check_session(call(t, net, 5, "agent", create), 3, "");
    assert(net->bridge.sessions->selected == 3 && net->bridge.agent->created == 3);
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, task, XZ_TASK_DONE);
    check_session(call(t, net, 6, "agent", "{\"action\":\"get_result\"}"), 2, "行程");
    check_session(call(t, net, 7, "agent", "{\"action\":\"ask\",\"text\":\"周二\",\"claw_session_id\":2}"), 2, "行程");
    assert(net->bridge.agent->submitted == 2 && net->bridge.sessions->selected == 3);
    assert(claw_im_catalog_get_by_session_id(net->bridge.catalog, 2, &web) == ESP_OK && !strcmp(web.channel, "web"));
    check_session(call(t, net, 8, "agent", "{\"action\":\"ask\",\"text\":\"花园\"}"), 3, "花园");
    check_session(call(t, net, 9, "agent", "{\"action\":\"select_session\",\"claw_session_id\":1}"), 1, "窗帘");
    assert(net->bridge.agent->submitted == 3 && net->bridge.sessions->selected == 1);

    const char *invalid[] = {
        "{\"action\":\"ask\",\"text\":\"yes\",\"reply_to\":7}", "{\"action\":\"ask\",\"text\":\"ok\",\"claw_session_id\":0}",
        "{\"action\":\"ask\",\"text\":\"ok\",\"claw_session_id\":1.5}", "{\"action\":\"ask\",\"text\":\"ok\",\"claw_session_id\":\"1\"}",
        "{\"action\":\"ask\",\"text\":\" /session delete 1\"}", "{\"action\":\"ask\",\"text\":\"ok\",\"text\":\"second\"}"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(member(call(t, net, 10, "agent", invalid[i]), "error"));
    }
    assert(member(call(t, net, 11, "agent", "{\"action\":\"create_session\",\"text\":\"no\"}"), "error"));
    assert(member(call(t, net, 12, "agent", "{\"action\":\"select_session\",\"title\":\"窗帘\"}"), "error"));
    check_failed(call(t, net, 13, "agent", "{\"action\":\"ask\",\"text\":\"deleted?\",\"claw_session_id\":4294967295}"), "failed");
    net->bridge.agent->private_id = 2;
    check_failed(call(t, net, 14, "agent", "{\"action\":\"ask\",\"text\":\"hidden?\",\"claw_session_id\":2}"), "failed");
    assert(!strstr(answer(call(t, net, 15, "agent", "{\"action\":\"list_sessions\"}")), "行程"));
    assert(net->bridge.agent->submitted == 3 && net->bridge.sessions->selected == 1);
    check_failed(call(t, net, 16, "agent", "{\"action\":\"ask\",\"text\":\"busy\"}"), "busy");
    rpc = call(t, net, 17, "agent", "{\"action\":\"ask\",\"text\":\"drop\"}");
    receipt(rpc, "done");
    assert(strstr(answer(rpc), "not_delivered"));
    rpc = call(t, net, 170, "agent", "{\"action\":\"ask\",\"text\":\"oversize\"}");
    receipt(rpc, "done");
    assert(strstr(answer(rpc), "result_too_large") && !strstr(answer(rpc), "execution_error"));
    rpc = call(t, net, 171, "agent", "{\"action\":\"ask\",\"text\":\"aggregation failure\"}");
    receipt(rpc, "done");
    assert(strstr(answer(rpc), "no_memory") && !strstr(answer(rpc), "execution_error"));
    rpc = call(t, net, 18, "agent", "{\"action\":\"ask\",\"text\":\"approve\"}");
    task = receipt(rpc, "needs_approval");
    assert(strstr(answer(rpc), "privileged"));
    check_failed(call(t, net, 19, "agent", "{\"action\":\"ask\",\"text\":\"yes\"}"), "busy");
    assert(receipt(call(t, net, 20, "agent", "{\"action\":\"get_result\"}"), "needs_approval") == task);
    receipt(task_call(t, net, 21, "cancel_task", task), "cancelling");
    wait_task(s, task, XZ_TASK_CANCELLED);
    assert(!net->bridge.agent->deleted && net->bridge.agent->cancelled == 1);

    // An interrupt with a lost route cannot prove cancellation.
    atomic_store(&net->bridge.agent->lose_cancel, true);
    task = receipt(call(t, net, 201, "agent", "{\"action\":\"ask\",\"text\":\"approve\"}"), "needs_approval");
    receipt(task_call(t, net, 202, "cancel_task", task), "cancelling");
    wait_task(s, task, XZ_TASK_UNKNOWN);
    check_failed(task_call(t, net, 203, "get_result", task), "unknown");
    atomic_store(&net->bridge.agent->lose_cancel, false);

    // The original turn can finish while an accepted interrupt is still pending.
    atomic_store(&net->bridge.agent->wait, true);
    atomic_store(&net->bridge.agent->delay_cancel, true);
    net->bridge.agent->cancelled = 0;
    task = receipt(call(t, net, 204, "agent", "{\"action\":\"ask\",\"text\":\"completed first\"}"), "running");
    receipt(task_call(t, net, 205, "cancel_task", task), "cancelling");
    while (!net->bridge.agent->cancelled) {
        usleep(1000);
    }
    receipt(task_call(t, net, 206, "get_result", task), "cancelling");
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, task, XZ_TASK_DONE);
    assert(strstr(answer(task_call(t, net, 207, "get_result", task)), "completed first"));
    atomic_store(&net->bridge.agent->delay_cancel, false);
    assert(claw_im_catalog_delete_session(net->bridge.catalog, first.id) == ESP_OK);
    check_failed(call(t, net, 22, "agent", "{\"action\":\"ask\",\"text\":\"gone\",\"claw_session_id\":1}"), "failed");
    check_session(call(t, net, 23, "agent", "{\"action\":\"ask\",\"text\":\"新话题\"}"), 4, "新话题");
    // Timeouts stop only the owned execution, leaving its binding intact.
    rpc = call(t, net, 24, "agent", "{\"action\":\"ask\",\"text\":\"timeout\"}");
    if (cJSON_IsFalse(member(member(rpc, "result"), "isError"))) {
        wait_task(s, receipt(rpc, "running"), XZ_TASK_TIMEOUT);
        rpc = call(t, net, 25, "agent", "{\"action\":\"get_result\"}");
    }
    check_failed(rpc, "timeout");
    assert(net->bridge.sessions->selected == 4 && net->bridge.agent->deleted == 1);

    // Filters apply before pagination, and identical names retain distinct IDs.
    for (unsigned i = 0; i < 5; i++) {
        check_session(call(t, net, 30 + i, "agent", "{\"action\":\"create_session\",\"title\":\"日程\"}"), 5 + i, "日程");
    }
    assert(net->bridge.agent->submitted == 4);
    page = cJSON_Parse(answer(call(t, net, 40, "agent", "{\"action\":\"list_sessions\",\"query\":\"日程\"}")));
    assert(cJSON_GetArraySize(member(page, "sessions")) == 4 && member(page, "next_cursor")->valueint == 4);
    assert(member(cJSON_GetArrayItem(member(page, "sessions"), 0), "claw_session_id")->valueint == 9);
    cJSON_Delete(page);
    page = cJSON_Parse(answer(call(t, net, 41, "agent", "{\"action\":\"list_sessions\",\"query\":\"日程\",\"cursor\":4}")));
    assert(cJSON_GetArraySize(member(page, "sessions")) == 1 && cJSON_IsNull(member(page, "next_cursor")));
    assert(member(cJSON_GetArrayItem(member(page, "sessions"), 0), "claw_session_id")->valueint == 5);
    cJSON_Delete(page);
    net->bridge.agent->private_id = 9;
    page = cJSON_Parse(answer(call(t, net, 42, "agent", "{\"action\":\"list_sessions\",\"query\":\"日程\"}")));
    assert(cJSON_IsNull(member(page, "selected_claw_session_id")));
    assert(cJSON_GetArraySize(member(page, "sessions")) == 4 && cJSON_IsNull(member(page, "next_cursor")));
    assert(member(cJSON_GetArrayItem(member(page, "sessions"), 0), "claw_session_id")->valueint == 8);
    cJSON_Delete(page);
    net->bridge.agent->private_id = 2;
    net->bridge.sessions->selected = 0;
    const char *rejected[] = {
        "{\"action\":\"ask\",\"text\":\"reject ingress\"}", "{\"action\":\"ask\",\"text\":\"reject actor\"}", "{\"action\":\"ask\",\"text\":\"busy\"}", "{\"action\":\"ask\",\"text\":\"consume ingress\"}"
    };
    for (size_t n = 0; n < sizeof(rejected) / sizeof(rejected[0]); ++n) {
        rpc = call(t, net, 43 + (int)n, "agent", rejected[n]);
        check_failed(rpc, n == 2 ? "busy" : "failed");
        uint32_t created = net->bridge.agent->created;
        assert(net->bridge.agent->deleted == created && !net->bridge.sessions->selected);
        assert(claw_im_catalog_get_by_session_id(net->bridge.catalog, created, &web) == ESP_ERR_NOT_FOUND);
    }
    delayed_admission(s, t, net, 600, XZ_TASK_FAILED);
    delayed_admission(s, t, net, 610, XZ_TASK_CANCELLED);
    delayed_admission(s, t, net, 620, XZ_TASK_DONE);
    xz_tools_close(t);
    s->running = false;
}

static void install_fixture(const char *root, const char *id, bool visible, const char *mode)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, id);
    assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof(path), "%s/%s/main.lua", root, id);
    FILE *file = fopen(path, "w");
    assert(file && fputs("assert(args.answer == 42); print('ready'); while true do end", file) >= 0 && fclose(file) == 0);
    snprintf(path, sizeof(path), "%s/%s/launcher.json", root, id);
    file = fopen(path, "w");
    assert(file && fprintf(file, "{\"schema_version\":1,\"id\":\"%s\",\"display_name\":\"游戏\",\"entry\":\"main.lua\","
                           "\"args\":{\"answer\":42},\"visible\":%s,\"run_mode\":\"%s\"}", id, visible ? "true" : "false", mode) > 0);
    assert(!fclose(file));
}

typedef struct {
    claw_app_service_handle_t apps;
    claw_xiaozhi_handle_t voice;
    unsigned opens;
} apps_host_t;

static void opened(void *ctx, uint32_t generation, const char *id)
{
    apps_host_t *host = ctx;
    assert(claw_xiaozhi_note_app_opened(host->voice, generation, id));
    ++host->opens;
}

static esp_err_t voice_apps(void *ctx, const claw_router_native_request_t *request)
{
    apps_host_t *host = ctx;
    return claw_app_service_voice_async(host->apps, &(claw_app_voice_request_t) {
        .arguments = request->event->payload_json, .execution = request->execution,
        .stop_requested = request->stop_requested, .complete = request->complete, .ctx = request->ctx,
        .timeout_reply = request->timeout_reply,
        .opened = opened, .opened_ctx = host
    });
}

static void timeout_query(xz_tools_t t, xz_transport_t net, const char *name, const char *invoke,
                          int rpc_id, const char *status, char *query, size_t capacity)
{
    const cJSON *failed = member(call(t, net, rpc_id, name, invoke), "result");
    assert(cJSON_IsTrue(member(failed, "isError")));
    const char *json = xz_string(cJSON_GetArrayItem(member(failed, "content"), 0), "text");
    cJSON *body = cJSON_Parse(json);
    assert(body && !strcmp(xz_string(body, "status"), status) && !strcmp(xz_string(body, "delivery_error"), "timeout"));
    const char *id = xz_string(body, "command_id");
    assert(id && strlen(id) == CLAW_APP_COMMAND_ID_SIZE - 1);
    int n = snprintf(query, capacity, "{\"action\":\"command_result\",\"app_id\":\"player\",\"command_id\":\"%s\"}", id);
    assert(n > 0 && (size_t)n < capacity);
    cJSON_Delete(body);
    assert(strstr(answer(call(t, net, rpc_id + 1, name, query)), status));
}

static void install_voice_app(const char *root, const char *id, bool visible, const char *mode, const char *permission)
{
    install_fixture(root, id, visible, mode);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s/main.lua", root, id);
    FILE *file = fopen(path, "w");
    assert(file && fputs("local app=require('app'); assert(app.ready()); while true do "
                         "local m=app.receive_command(); if m then assert(app.reply(m.command_id,{temperature=24})) end end",
                         file) >= 0 && !fclose(file));
    snprintf(path, sizeof(path), "%s/%s/launcher.json", root, id);
    file = fopen(path, "w");
    assert(file && fprintf(file, "{\"schema_version\":1,\"id\":\"%s\",\"entry\":\"main.lua\",\"visible\":%s,"
                           "\"run_mode\":\"%s\",\"allow_voice\":%s,\"commands\":{\"internal\":{},"
                           "\"read\":{\"allow_voice\":true,\"auto_start\":true}}}",
                           id, visible ? "true" : "false", mode, permission) > 0 && !fclose(file));
}

static void background_apps(claw_lua_runtime_handle_t runtime, xz_tools_t t, xz_transport_t net, apps_host_t *host)
{
    const char *name = "apps";
    unsigned opens = host->opens;
    const char *status = "{\"action\":\"status\",\"app_id\":\"sensor\"}";
    const char *start = "{\"action\":\"start\",\"app_id\":\"sensor\",\"wait_ready\":true}";
    const char *stop = "{\"action\":\"stop\",\"app_id\":\"sensor\"}";
    const char *invoke = "{\"action\":\"invoke\",\"app_id\":\"sensor\",\"command\":\"read\"}";
    const char *details = answer(call(t, net, 200, name, "{\"action\":\"describe\",\"app_id\":\"sensor\"}"));
    assert(strstr(details, "\"run_mode\":\"background\"") && strstr(details, "\"visible\":false"));
    assert(strstr(details, "\"read\"") && !strstr(details, "internal") && !strstr(details, "main.lua"));
    assert(strstr(answer(call(t, net, 201, name, status)), "stopped"));
    assert(cJSON_IsTrue(member(member(call(t, net, 202, name,
                                           "{\"action\":\"invoke\",\"app_id\":\"sensor\",\"command\":\"internal\"}"), "result"), "isError")));
    assert(strstr(answer(call(t, net, 203, name, status)), "stopped"));
    // Automatic start coexists with the foreground game and never dismisses the voice panel.
    assert(strstr(answer(call(t, net, 204, name, invoke)), "\"temperature\":24"));
    assert(strstr(answer(call(t, net, 205, name, status)), "ready"));
    assert(strstr(answer(call(t, net, 206, name, start)), "ready"));
    assert(strstr(answer(call(t, net, 207, name, "{\"action\":\"status\",\"app_id\":\"game\"}")), "running"));
    assert(host->opens == opens && !strcmp(host->voice->status.last_opened_app, "game"));

    const claw_execution_context_t service = {.source = CLAW_EXECUTION_SERVICE, .principal = "test"};
    for (int round = 0; round < 2; ++round) {
        if (round) {
            assert(strstr(answer(call(t, net, 211, name, start)), "ready"));
        }
        cJSON *reply = cJSON_Parse(answer(call(t, net, 208 + round, name, stop)));
        assert(reply && !strcmp(xz_string(reply, "status"), "stopping"));
        claw_lua_job_snapshot_t snap;
        assert(claw_lua_runtime_wait(runtime, xz_string(reply, "job_id"), &service, WAIT_MS, &snap) == ESP_OK);
        assert(snap.status == CLAW_LUA_JOB_STOPPED);
        claw_lua_runtime_snapshot_free(&snap);
        cJSON_Delete(reply);
    }
    assert(strstr(answer(call(t, net, 212, name, status)), "stopped"));
    assert(host->opens == opens);
}

static void apps_flow(claw_lua_runtime_handle_t runtime, claw_xiaozhi_handle_t s, xz_transport_t net, const char *root)
{
    const char *name = XZ_APPS_TOOL;
    const char *start = "{\"action\":\"start\",\"app_id\":\"game\"}";
    xz_tools_t t;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && s->status.generation == 1);
    assert(xz_tools_open(s, &t) == ESP_OK);
    assert(app_registry_init() == ESP_OK && app_registry_add_directory(root) == ESP_OK);
    assert(member(call(t, net, 1, "desktop_apps", "{\"action\":\"list\"}"), "error"));
    assert(strstr(answer(call(t, net, 2, name, "{\"action\":\"list\"}")), "\"apps\":[]"));
    install_fixture(root, "game", true, "foreground");
    install_fixture(root, "other", true, "foreground");
    install_fixture(root, "secret", false, "foreground");
    install_fixture(root, "worker", true, "background");
    install_voice_app(root, "sensor", false, "background", "true");
    install_voice_app(root, "audio", true, "background", "true");
    install_voice_app(root, "hidden", false, "foreground", "true");
    install_voice_app(root, "denied", true, "foreground", "false");
    install_voice_app(root, "invalid", true, "foreground", "\"true\"");
    char invalid[512];
    snprintf(invalid, sizeof(invalid), "%s/invalid", root);
    app_registry_validation_issue_t issue;
    assert(app_registry_validate_details("invalid", invalid, &issue) == ESP_ERR_INVALID_ARG);
    assert(!strcmp(issue.field, "allow_voice"));
    free(issue.path);
    assert(app_registry_reload() == ESP_OK);
    char entry[512], saved[512];
    snprintf(entry, sizeof(entry), "%s/other/main.lua", root);
    snprintf(saved, sizeof(saved), "%s/other/saved.lua", root);
    assert(rename(entry, saved) == 0);
    cJSON *failed = member(call(t, net, 80, name, "{\"action\":\"start\",\"app_id\":\"other\"}"), "result");
    assert(cJSON_IsTrue(member(failed, "isError")));
    assert(strstr(xz_string(cJSON_GetArrayItem(member(failed, "content"), 0), "text"), "app_unreadable"));
    assert(!s->status.last_opened_app[0]);
    assert(rename(saved, entry) == 0);
    const char *list = answer(call(t, net, 3, name, "{\"action\":\"list\"}"));
    assert(strstr(list, "game") && strstr(list, "other") && strstr(list, "游戏") && !strstr(list, "secret") && !strstr(list, "worker"));
    assert(strstr(list, "sensor") && strstr(list, "audio") && strstr(list, "hidden"));
    assert(!strstr(list, "invalid") && !strstr(list, "denied") && !strstr(list, "main.lua"));
    assert(strstr(list, "\"run_mode\":\"background\"") && strstr(list, "\"visible\":false"));
    assert(cJSON_IsTrue(member(member(call(t, net, 83, name,
                                           "{\"action\":\"invoke\",\"app_id\":\"denied\",\"command\":\"read\"}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(call(t, net, 84, name, "{\"action\":\"start\",\"app_id\":\"denied\"}"), "result"), "isError")));
    for (unsigned i = 0; i < 7; ++i) {
        char id[16];
        snprintf(id, sizeof(id), "extra_%u", i);
        install_fixture(root, id, true, "foreground");
    }
    assert(app_registry_reload() == ESP_OK);
    cJSON *page = cJSON_Parse(answer(call(t, net, 10, name, "{\"action\":\"list\"}")));
    assert(member(page, "next_cursor")->valueint == 8 && cJSON_GetArraySize(member(page, "apps")) == 8);
    cJSON_Delete(page);
    page = cJSON_Parse(answer(call(t, net, 11, name, "{\"action\":\"list\",\"cursor\":8}")));
    assert(cJSON_IsNull(member(page, "next_cursor")) && cJSON_GetArraySize(member(page, "apps")) == 4);
    cJSON_Delete(page);
    assert(member(call(t, net, 4, name, "{\"action\":\"start\",\"app_id\":\"game\",\"replace\":true}"), "error"));
    assert(cJSON_IsTrue(member(member(call(t, net, 5, name, "{\"action\":\"start\",\"app_id\":\"secret\"}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(call(t, net, 6, name, "{\"action\":\"start\",\"app_id\":\"worker\"}"), "result"), "isError")));
    char rule[512];
    int written = snprintf(rule, sizeof(rule), "{\"id\":\"silence_apps\",\"match\":{\"source\":\"xiaozhi\","
                           "\"event_type\":\"tool\",\"event_key\":\"%s\"},\"actions\":[{\"type\":\"drop\"}]}", name);
    assert(written > 0 && (size_t)written < sizeof(rule));
    assert(claw_event_router_add_rule_json(s->router, rule) == ESP_OK);
    assert(cJSON_IsTrue(member(member(call(t, net, 81, name, start), "result"), "isError")));
    assert(((apps_host_t *)s->apps_ctx)->opens == 0);
    assert(claw_event_router_delete_rule(s->router, "silence_apps") == ESP_OK);
    assert(strstr(answer(call(t, net, 82, name, "{\"action\":\"status\",\"app_id\":\"game\"}")), "stopped"));
    cJSON *body = cJSON_Parse(answer(call(t, net, 7, name, start)));
    assert(body && !strcmp(xz_string(body, "status"), "started") && !strcmp(s->status.last_opened_app, "game"));
    claw_lua_job_id_t job;
    strlcpy(job, xz_string(body, "job_id"), sizeof(job));
    cJSON_Delete(body);
    assert(strstr(answer(call(t, net, 7, name, start)), "started"));
    assert(member(call(t, net, 7, name, "{\"action\":\"start\",\"app_id\":\"other\"}"), "error"));
    assert(cJSON_IsTrue(member(member(call(t, net, 8, name, "{\"action\":\"start\",\"app_id\":\"other\"}"), "result"), "isError")));
    const char *again = answer(call(t, net, 9, name, start));
    assert(strstr(again, "already_running") && strstr(again, job) && ((apps_host_t *)s->apps_ctx)->opens == 2);
    background_apps(runtime, t, net, s->apps_ctx);
    xz_tools_close(t);
    s->running = false;
    // The job keeps its manifest args, display slot and lifetime beyond the voice call and its deadline.
    host_advance_time(APP_LATE_US);
    const claw_execution_context_t ctx = {.source = CLAW_EXECUTION_MCP, .principal = "xiaozhi", .session_id = 1};
    claw_lua_job_snapshot_t snap;
    assert(claw_lua_runtime_get(runtime, job, &ctx, &snap) == ESP_OK && !claw_lua_job_status_terminal(snap.status));
    assert(strstr(snap.json, "\"exclusive\":\"display\"") && strstr(snap.json, "app:game"));
    claw_lua_runtime_snapshot_free(&snap);
    assert(claw_lua_runtime_cancel(runtime, job, &ctx) == ESP_OK);
    assert(claw_lua_runtime_wait(runtime, job, &ctx, WAIT_MS, &snap) == ESP_OK);
    claw_lua_runtime_snapshot_free(&snap);
    run_config(runtime, CLAW_EXECUTION_MCP, "local j,e=require('app').start('game'); assert(not j and e.code=='denied')");

    // Installed Apps explicitly declare public operations. A cold invocation
    // reaches only the started instance and returns that instance's business value.
    install_fixture(root, "player", true, "foreground");
    snprintf(entry, sizeof(entry), "%s/player/main.lua", root);
    FILE *file = fopen(entry, "w");
    assert(file && fputs("local app=require('app'); assert(app.ready()); local n=0; while true do "
                         "local m=app.receive_command(); if m then n=n+1; "
                         "assert(app.reply(m.command_id,{volume=m.payload.volume,count=n})) end end", file) >= 0 && !fclose(file));
    snprintf(entry, sizeof(entry), "%s/player/launcher.json", root);
    file = fopen(entry, "w");
    assert(file && fputs("{\"schema_version\":1,\"id\":\"player\",\"entry\":\"main.lua\",\"commands\":{"
                         "\"private\":{\"apps\":[\"game\"]},\"pause\":{\"allow_voice\":true},"
                         "\"set\":{\"description\":\"Set volume\",\"allow_voice\":true,\"auto_start\":true,"
                         "\"apps\":[\"game\"],\"parameters\":{\"note\":{\"type\":\"string\"},"
                         "\"volume\":{\"type\":\"integer\",\"required\":true}}}}}", file) >= 0 && !fclose(file));
    assert(app_registry_reload() == ESP_OK);
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    assert(!claw_xiaozhi_note_app_opened(s, 1, "stale"));
    // Visibility is a Launcher setting. A hidden foreground App can opt in independently.
    assert(strstr(answer(call(t, net, 130, name, "{\"action\":\"start\",\"app_id\":\"hidden\",\"wait_ready\":true}")), "ready"));
    assert(!strcmp(s->status.last_opened_app, "hidden"));
    body = cJSON_Parse(answer(call(t, net, 131, name, "{\"action\":\"stop\",\"app_id\":\"hidden\"}")));
    assert(!strcmp(xz_string(body, "status"), "stopping"));
    const claw_execution_context_t cleanup = {.source = CLAW_EXECUTION_SERVICE, .principal = "test"};
    assert(claw_lua_runtime_wait(runtime, xz_string(body, "job_id"), &cleanup, WAIT_MS, &snap) == ESP_OK);
    claw_lua_runtime_snapshot_free(&snap);
    cJSON_Delete(body);
    const char *description = answer(call(t, net, 1, name, "{\"action\":\"describe\",\"app_id\":\"player\"}"));
    assert(strstr(description, "Set volume") && !strstr(description, "private") && !strstr(description, "game"));
    const char *status = "{\"action\":\"status\",\"app_id\":\"player\"}";
    const char *stop = "{\"action\":\"stop\",\"app_id\":\"player\"}";
    const char *set = "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"set\",\"payload\":{\"volume\":50}}";
    assert(cJSON_IsTrue(member(member(call(t, net, 2, name, "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"private\"}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(call(t, net, 3, name, "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"pause\"}"), "result"), "isError")));
    assert(member(call(t, net, 4, name, "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"set\"}"), "error"));
    assert(strstr(answer(call(t, net, 5, name, status)), "stopped"));
    // A packet that is one byte over the inbox budget must not start the player.
    // The largest valid packet should still produce exactly one business reply on replay.
    const char envelope[] = "{\"command\":\"set\",\"payload\":{\"volume\":50,\"note\":\"\"},\"command_id\":\"\"}";
    int padding = CLAW_APP_COMMAND_BYTES - CLAW_APP_COMMAND_ID_SIZE - (sizeof(envelope) - 1)
                  - (CLAW_APP_COMMAND_ID_SIZE - 1);
    char request[CLAW_APP_COMMAND_BYTES + 128];
    const char *format = "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"set\","
                         "\"payload\":{\"volume\":50,\"note\":\"%0*d\"}}";
    int size = snprintf(request, sizeof(request), format, padding + 1, 0);
    assert(size > 0 && (size_t)size < sizeof(request));
    unsigned opens = ((apps_host_t *)s->apps_ctx)->opens;
    const cJSON *rejected = member(call(t, net, 500, name, request), "result");
    assert(cJSON_IsTrue(member(rejected, "isError")));
    assert(strstr(xz_string(cJSON_GetArrayItem(member(rejected, "content"), 0), "text"), "payload_too_large"));
    assert(((apps_host_t *)s->apps_ctx)->opens == opens);
    assert(strstr(answer(call(t, net, 501, name, status)), "stopped"));
    size = snprintf(request, sizeof(request), format, padding, 0);
    assert(size > 0 && (size_t)size < sizeof(request));
    for (int retry = 0; retry < 2; ++retry) {
        body = cJSON_Parse(answer(call(t, net, 6, name, request)));
        assert(body && member(body, "volume")->valueint == 50 && member(body, "count")->valueint == 1);
        cJSON_Delete(body);
    }
    assert(strstr(answer(call(t, net, 7, name, status)), "ready"));
    assert(strstr(answer(call(t, net, 8, name, "{\"action\":\"start\",\"app_id\":\"player\",\"wait_ready\":true}")), "ready"));
    assert(strstr(answer(call(t, net, 9, name, set)), "\"count\":2"));
    // An expired, unclaimed command must never execute. A claimed command
    // may finish late, and retransmission must not invoke it a second time.
    char query[128];
    atomic_store(&expire_inbox, true);
    timeout_query(t, net, name, set, 100, "not_delivered", query, sizeof(query));
    assert(!atomic_load(&expire_inbox));
    atomic_store(&hold_consumed, true);
    timeout_query(t, net, name, set, 102, "unknown", query, sizeof(query));
    atomic_store(&hold_consumed, false);
    assert(cJSON_IsTrue(member(member(call(t, net, 102, name, set), "result"), "isError")));
    assert(strstr(answer(call(t, net, 104, name, set)), "\"count\":4"));
    body = cJSON_Parse(answer(call(t, net, 105, name, query)));
    assert(body && !strcmp(xz_string(body, "status"), "replied") && member(member(body, "value"), "count")->valueint == 3);
    cJSON_Delete(body);
    char wrong[128];
    strcpy(wrong, query);
    memcpy(strstr(wrong, "player"), "absent", 6);
    assert(cJSON_IsTrue(member(member(call(t, net, 106, name, wrong), "result"), "isError")));
    body = cJSON_Parse(answer(call(t, net, 10, name, stop)));
    assert(!strcmp(xz_string(body, "status"), "stopping"));
    strlcpy(job, xz_string(body, "job_id"), sizeof(job));
    cJSON_Delete(body);
    const claw_execution_context_t host = {.source = CLAW_EXECUTION_SERVICE, .principal = "launcher"};
    assert(claw_lua_runtime_wait(runtime, job, &host, WAIT_MS, &snap) == ESP_OK);
    assert(snap.status == CLAW_LUA_JOB_STOPPED);
    claw_lua_runtime_snapshot_free(&snap);
    assert(strstr(answer(call(t, net, 11, name, status)), "stopped"));
    assert(claw_app_service_start(((apps_host_t *)s->apps_ctx)->apps, "game", NULL, false, &host, job) == ESP_OK);
    assert(cJSON_IsTrue(member(member(call(t, net, 12, name, "{\"action\":\"stop\",\"app_id\":\"game\"}"), "result"), "isError")));
    assert(claw_lua_runtime_cancel(runtime, job, &host) == ESP_OK);
    assert(claw_lua_runtime_wait(runtime, job, &host, WAIT_MS, &snap) == ESP_OK);
    claw_lua_runtime_snapshot_free(&snap);
    // Reusing a background instance in a later conversation must not transfer stop permission.
    const char *audio = "{\"action\":\"start\",\"app_id\":\"audio\",\"wait_ready\":true}";
    body = cJSON_Parse(answer(call(t, net, 108, name, audio)));
    assert(!strcmp(xz_string(body, "status"), "ready"));
    strlcpy(job, xz_string(body, "job_id"), sizeof(job));
    cJSON_Delete(body);
    xz_tools_close(t);
    s->running = false;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    assert(strstr(answer(call(t, net, 109, name, audio)), job));
    assert(cJSON_IsTrue(member(member(call(t, net, 110, name, "{\"action\":\"stop\",\"app_id\":\"audio\"}"), "result"), "isError")));
    assert(strstr(answer(call(t, net, 111, name, "{\"action\":\"status\",\"app_id\":\"audio\"}")), "ready"));
    assert(claw_lua_runtime_cancel(runtime, job, &host) == ESP_OK);
    assert(claw_lua_runtime_wait(runtime, job, &host, WAIT_MS, &snap) == ESP_OK);
    claw_lua_runtime_snapshot_free(&snap);
    assert(cJSON_IsTrue(member(member(call(t, net, 107, name, query), "result"), "isError")));
    xz_tools_close(t);
    s->running = false;
    app_registry_deinit();
    cJSON_Delete(net->reply);
    net->reply = NULL;
}

// Both App and Agent controls must respect the active Router rule snapshot.
static void routed_tools(claw_xiaozhi_handle_t s, xz_transport_t net, struct agent_host_t *agent, const char *path)
{
    FILE *file = fopen(path, "w");
    assert(file && fputs("return args", file) >= 0 && !fclose(file));
    assert(claw_event_router_add_rule_json(s->router,
                                           "{\"id\":\"block\",\"match\":{\"source\":\"xiaozhi\",\"event_type\":\"tool\","
                                           "\"event_key\":\"agent_sessions\"},\"actions\":[{\"type\":\"drop\"}]}") == ESP_OK);
    xz_tools_t tools;
    assert(xz_tools_open(s, &tools) == ESP_OK);
    unsigned before = atomic_load(&agent->created);
    cJSON *result = member(call(tools, net, 303, "agent", "{\"action\":\"create_session\"}"), "result");
    assert(cJSON_IsTrue(member(result, "isError")) && atomic_load(&agent->created) == before);
    assert(claw_event_router_delete_rule(s->router, "block") == ESP_OK);

    // Install one override at a time so a wrong event key cannot match another case.
    static const struct {
        const char *tool, *arguments, *key, *payload;
    } cases[] = {
        {"apps", "{\"action\":\"list\"}", "apps", "{\"action\":\"list\"}"},
        {"agent", "{\"action\":\"get_result\",\"task_id\":12}", "get_agent_result", "{\"task_id\":12}"},
        {"agent", "{\"action\":\"cancel_task\",\"task_id\":12}", "cancel_agent_task", "{\"task_id\":12}"},
        {"agent", "{\"action\":\"list_sessions\",\"cursor\":4}", "agent_sessions", "{\"action\":\"list\",\"cursor\":4}"},
        {"agent", "{\"action\":\"create_session\",\"title\":\"test\"}", "agent_sessions", "{\"action\":\"create\",\"title\":\"test\"}"},
        {"agent", "{\"action\":\"select_session\",\"claw_session_id\":3}", "agent_sessions", "{\"action\":\"select\",\"claw_session_id\":3}"}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        char rule[768];
        int length = snprintf(rule, sizeof(rule),
                              "{\"id\":\"override\",\"match\":{\"source\":\"xiaozhi\",\"event_type\":\"tool\","
                              "\"event_key\":\"%s\"},\"actions\":[{\"type\":\"run_script\",\"reply\":true,"
                              "\"input\":{\"path\":\"%s\",\"args\":\"{{event.payload}}\"}}]}", cases[i].key, path);
        assert(length > 0 && (size_t)length < sizeof(rule));
        assert(claw_event_router_add_rule_json(s->router, rule) == ESP_OK);
        cJSON *body = cJSON_Parse(answer(call(tools, net, 310 + (int)i, cases[i].tool, cases[i].arguments)));
        cJSON *expected = cJSON_Parse(cases[i].payload);
        assert(cJSON_Compare(body, expected, true));
        cJSON_Delete(expected);
        cJSON_Delete(body);
        assert(claw_event_router_delete_rule(s->router, "override") == ESP_OK);
    }
    assert(atomic_load(&agent->created) == before);
    xz_tools_close(tools);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    char results[256], path[256];
    snprintf(results, sizeof(results), "%s/results", argv[1]);
    snprintf(path, sizeof(path), "%s/override.lua", argv[1]);
    const claw_lua_runtime_config_t config = {
        .max_jobs = 8, .max_concurrent = 4, .max_script_bytes = 65536, .max_args_bytes = 16384, .max_vm_bytes = 512 * 1024,
        .max_result_bytes = 32768, .max_inline_result_bytes = 8192, .log_bytes = 256, .result_storage_bytes = 32768,
        .result_ttl_seconds = 600, .task_stack_bytes = 16384, .max_nested_depth = 4, .default_timeout_ms = WAIT_MS,
        .system_root = "/system", .data_root = argv[1], .results_dir = results
    };
    claw_lua_runtime_handle_t lua;
    assert(claw_lua_runtime_create(&config, &lua) == ESP_OK);
    char rules[256];
    snprintf(rules, sizeof(rules), "%s/rules.json", argv[1]);
    FILE *file = fopen(rules, "w");
    // A consumed message must terminate delegation without submitting an Agent turn.
    assert(file && fputs("[{\"id\":\"block_prompt\",\"consume_on_match\":true,"
                         "\"match\":{\"source\":\"xiaozhi\",\"event_type\":\"message\",\"text\":\"consume ingress\"},"
                         "\"actions\":[{\"type\":\"drop\"}]},"
                         "{\"id\":\"forward\",\"match\":{\"event_type\":\"message\",\"event_key\":\"text\"},"
                         "\"actions\":[{\"type\":\"agent_input\",\"input\":{\"text\":\"{{event.text}}\"}}]}]", file) >= 0 && !fclose(file));
    struct agent_host_t agent = {0};
    claw_event_router_config_t options = CLAW_EVENT_ROUTER_DEFAULT_CONFIG();
    voice_fixture_routes(&options, &agent);
    options.runtime = lua;
    options.rules_path = rules;
    claw_event_router_handle_t router;
    assert(claw_event_router_create(&options, &router) == ESP_OK);
    agent.router = router;
    assert(claw_event_router_start(router) == ESP_OK);
    claw_app_service_handle_t apps;
    assert(claw_app_service_create(&(claw_app_service_config_t) {
        .runtime = lua
    }, &apps) == ESP_OK);
    assert(lua_module_app_desc.install(lua, apps) == ESP_OK);
    struct xz_transport net = {0};
    claw_xiaozhi_handle_t s;
    struct claw_im_session_t sessions = {0};
    claw_xiaozhi_config_t cfg = {.board = "host", .router = router};
    char catalog_path[256];
    snprintf(catalog_path, sizeof(catalog_path), "%s/sessions.json", argv[1]);
    claw_im_catalog_config_t catalog = {.path = catalog_path, .agent = &agent, .publish_input = web_prompt};
    claw_im_gateway_config_t gateway = CLAW_IM_GATEWAY_DEFAULT_CONFIG();
    gateway.inbound_handler = voice_fixture_inbound;
    gateway.inbound_user_ctx = &agent;
    assert(claw_im_catalog_create(&catalog, &net.bridge.catalog) == ESP_OK);
    assert(claw_im_gateway_create(&gateway, &net.bridge.gateway) == ESP_OK);
    net.bridge.agent = &agent;
    net.bridge.sessions = &sessions;
    agent.gateway = net.bridge.gateway;
    assert(app_voice_create(&net.bridge, &agent.voice) == ESP_OK);
    cfg.channel = app_voice_channel(agent.voice);
    assert(claw_xiaozhi_create(&cfg, &s) == ESP_OK);
    assert(cfg.channel.enable(cfg.channel.ctx, true) == ESP_OK);
    s->enabled = true;
    assert(claw_service_ref_set(s->ref, s) == ESP_OK);
    assert(lua_module_xiaozhi_desc.install(lua, s->ref) == ESP_OK);
    assert(claw_lua_runtime_start(lua) == ESP_OK);
    run_config(lua, CLAW_EXECUTION_CONSOLE,
               "local v = require('xiaozhi'); assert(v.status().agent_calls == 0 and v.open_chat); "
               "assert(not v.publish_script and not v.register_script and not v.list_scripts and not v.unpublish_script)");
    discovery(s, &net);
    quiet_window();
    hints(s, &net);
    conversation(s, &net);
    session_flow(s, &net);
    assert(claw_xiaozhi_stop(s, WAIT_MS) == ESP_OK);
    test_voice_worker(s, &net);
    cJSON_Delete(net.reply);
    assert(claw_lua_runtime_stop(lua, WAIT_MS) == ESP_OK);
    assert(claw_xiaozhi_delete(s) == ESP_OK);
    net.reply = NULL;
    apps_host_t host = {.apps = apps};
    cfg.apps = voice_apps;
    cfg.apps_ctx = &host;
    assert(claw_xiaozhi_create(&cfg, &s) == ESP_OK);
    host.voice = s;
    assert(cfg.channel.enable(cfg.channel.ctx, true) == ESP_OK);
    assert(claw_lua_runtime_start(lua) == ESP_OK);
    s->enabled = true;
    discovery(s, &net);
    char apps_dir[256];
    snprintf(apps_dir, sizeof(apps_dir), "%s/apps", argv[1]);
    assert(mkdir(apps_dir, 0700) == 0);
    apps_flow(lua, s, &net, apps_dir);
    routed_tools(s, &net, &agent, path);
    cJSON_Delete(net.reply);
    assert(claw_xiaozhi_stop(s, WAIT_MS) == ESP_OK);
    assert(claw_lua_runtime_stop(lua, WAIT_MS) == ESP_OK);
    assert(claw_im_gateway_stop(net.bridge.gateway, WAIT_MS) == ESP_OK);
    assert(claw_xiaozhi_delete(s) == ESP_OK);
    assert(claw_event_router_stop(router, WAIT_MS) == ESP_OK);
    assert(claw_event_router_delete(router) == ESP_OK);
    while (atomic_load(&agent.workers)) {
        usleep(1000);
    }
    assert(app_voice_delete(agent.voice) == ESP_OK);
    assert(claw_im_gateway_delete(net.bridge.gateway) == ESP_OK);
    assert(claw_im_catalog_delete(net.bridge.catalog) == ESP_OK);
    assert(claw_app_service_delete(apps) == ESP_OK);
    assert(claw_lua_runtime_delete(lua) == ESP_OK);
    puts("Xiaozhi voice admission, discovery and task lifecycle passed");
    return 0;
}
