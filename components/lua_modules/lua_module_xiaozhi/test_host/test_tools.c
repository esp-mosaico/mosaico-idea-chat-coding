/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "esp_timer.h"
#include "lua_module_app.h"
#include "lua_module_xiaozhi.h"
#include "xiaozhi_internal.h"
#include "xz_script_private.h"
#include "app_voice.h"
#include <pthread.h>
#include "xiaozhi_quiet.h"

#define WAIT_MS 5000
#define member cJSON_GetObjectItemCaseSensitive

// Inject ENOSPC only on the publishing thread, leaving concurrent Lua jobs unaffected.
static _Thread_local bool disk_full;
ssize_t __real_write(int fd, const void *data, size_t size);
ssize_t __wrap_write(int fd, const void *data, size_t size)
{
    if (disk_full) {
        errno = ENOSPC;
        return -1;
    }
    return __real_write(fd, data, size);
}

// Hold a committed record open to exercise cancellation, deadlines and
// discovery without depending on filesystem speed or worker scheduling.
static atomic_bool pause_read, reading;
static pthread_t caller;
FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode)
{
    if (atomic_load(&pause_read) && !strcmp(mode, "rb") && strstr(path, ".tool")) {
        assert(!pthread_equal(pthread_self(), caller));
        atomic_store(&reading, true);
        while (atomic_load(&pause_read)) {
            usleep(1000);
        }
    }
    return __real_fopen(path, mode);
}

void host_advance_time(int64_t us);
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

// Real IM catalog and gateway with an in-memory Agent and a single chat binding.
struct agent_host_t {
    app_voice_handle_t voice;
    claw_im_gateway_handle_t gateway;
    atomic_uint workers;
    atomic_bool wait;
    atomic_uint created, deleted, private_id, submitted, cancelled;
};

struct claw_im_session_t {
    atomic_uint selected;
};

esp_err_t claw_im_session_get_selected(claw_im_session_handle_t h, const char *channel, const char *chat, uint32_t *id)
{
    assert(!strcmp(channel, "xiaozhi") && !strcmp(chat, "voice"));
    *id = h->selected;
    return *id ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t claw_im_session_select(claw_im_session_handle_t h, const char *channel, const char *chat, uint32_t id)
{
    assert(!strcmp(channel, "xiaozhi") && !strcmp(chat, "voice"));
    h->selected = id;
    return ESP_OK;
}

esp_err_t agent_host_session_create(agent_host_handle_t host, const claw_execution_context_t *ctx,
                                    claw_agent_session_persistence_t persistence, uint32_t *out)
{
    assert(host && ctx && persistence == CLAW_AGENT_SESSION_PERSISTENCE_PERSISTENT);
    *out = ++host->created;
    return ESP_OK;
}

esp_err_t agent_host_session_open(agent_host_handle_t host, const claw_execution_context_t *ctx, uint32_t id)
{
    assert(host && ctx && id);
    return id > host->created || id == host->deleted ? ESP_ERR_NOT_FOUND : ESP_OK;
}

esp_err_t agent_host_session_delete(agent_host_handle_t host, const claw_execution_context_t *ctx, uint32_t id)
{
    assert(host && ctx && id);
    host->deleted = id;
    return ESP_OK;
}

esp_err_t agent_host_session_list(agent_host_handle_t host, const claw_execution_context_t *ctx,
                                  uint32_t *ids, size_t capacity, size_t *count)
{
    assert(ctx);
    *count = 0;
    for (uint32_t id = 1; id <= host->created; ++id) {
        if (id != host->deleted) {
            if (*count < capacity) {
                ids[*count] = id;
            }
            ++*count;
        }
    }
    return *count > capacity ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

bool agent_host_session_is_private(agent_host_handle_t host, uint32_t id)
{
    return id == host->private_id;
}

esp_err_t agent_host_session_cancel_exclusive(agent_host_handle_t host, const claw_execution_context_t *ctx, uint32_t id)
{
    assert(!strcmp(ctx->channel, "xiaozhi") && *ctx->correlation_id);
    host->cancelled = id;
    return ESP_OK;
}

static void completed(esp_err_t err, void *ctx)
{
    (void)err;
    (void)ctx;
}

static esp_err_t inbound(const claw_im_gateway_inbound_event_t *msg, void *arg)
{
    struct agent_host_t *host = arg;
    assert(msg->session_id && !strcmp(msg->source, "xiaozhi"));
    const claw_execution_context_t ctx = {
        .source = CLAW_EXECUTION_ROUTER, .session_id = msg->session_id, .channel = msg->channel,
        .chat_id = msg->chat_id, .correlation_id = msg->message_id
    };
    const agent_host_input_control_t control = {.complete = completed};
    esp_err_t err;
    do {
        err = app_voice_input(host->voice, &ctx, msg->text, &control);
    } while (err == ESP_ERR_NOT_FINISHED);
    return err;
}

static esp_err_t emit_turn(agent_host_handle_t host, const claw_execution_context_t *ctx,
                           uint32_t id, const char *text)
{
    if (!strcmp(text, "busy")) {
        return ESP_ERR_NOT_FINISHED;
    }
    host->submitted = id;
    claw_agent_event_t event = {.kind = CLAW_AGENT_EVENT_KIND_TURN_STARTED};
    event.data.turn_started.origin = CLAW_AGENT_TURN_ORIGIN_USER;
    agent_host_reply_route_t route = {0};
    strcpy(route.channel, ctx->channel);
    strcpy(route.chat_id, ctx->chat_id);
    strlcpy(route.correlation_id, ctx->correlation_id, sizeof(route.correlation_id));
    agent_host_event_t e = {.event = &event, .route = &route, .text = text, .session_id = id, .turn_id = 1};
    app_voice_event(host->voice, &e, NULL);
    if (!strcmp(text, "approve")) {
        event.kind = CLAW_AGENT_EVENT_KIND_INPUT_REQUESTED;
        event.data.input_requested.tool_call.name = "privileged";
        e.request_id = 7;
        assert(app_voice_event(host->voice, &e, NULL));
        return ESP_OK;
    }
    if (atomic_load(&host->wait)) {
        host_advance_time(XZ_AGENT_INLINE_MS * 1000LL);
        while (atomic_load(&host->wait)) {
            usleep(1000);
        }
    }
    if (!strcmp(text, "fail")) {
        return ESP_FAIL;
    }
    if (!strcmp(text, "timeout")) {
        host_advance_time(301LL * 1000000);
        return ESP_OK;
    }
    if (!strcmp(text, "cancel me")) {
        return ESP_OK;
    }
    event.kind = CLAW_AGENT_EVENT_KIND_OUTPUT_END;
    if (!strcmp(text, "drop")) {
        app_voice_event(host->voice, &e, "dropped");
        claw_event_t dropped = {.session_id = id, .event_id = "dropped", .source = "agent"};
        strcpy(dropped.correlation_id, ctx->correlation_id);
        app_voice_route_finished(host->voice, &dropped, ESP_OK);
        event.kind = CLAW_AGENT_EVENT_KIND_TURN_ENDED;
        app_voice_event(host->voice, &e, NULL);
        return ESP_OK;
    }
    app_voice_event(host->voice, &e, "earlier");
    app_voice_event(host->voice, &e, ctx->correlation_id);
    claw_im_gateway_message_t msg = {
        .session_id = id, .channel = ctx->channel, .chat_id = ctx->chat_id, .message = text, .message_id = "earlier"
    };
    assert(claw_im_gateway_send_message(host->gateway, &msg) == ESP_ERR_NOT_FOUND);
    msg.message_id = ctx->correlation_id;
    event.kind = CLAW_AGENT_EVENT_KIND_TURN_ENDED;
    if (id % 2) {
        app_voice_event(host->voice, &e, NULL);
    }
    assert(claw_im_gateway_send_message(host->gateway, &msg) == ESP_OK);
    if (!(id % 2)) {
        app_voice_event(host->voice, &e, NULL);
    }
    return ESP_OK;
}

typedef struct {
    agent_host_handle_t host;
    uint32_t id;
    char *text;
    char correlation[96];
    agent_host_input_control_t control;
} turn_fixture_t;

static void *fixture_stream(void *arg)
{
    turn_fixture_t *work = arg;
    const claw_execution_context_t ctx = {
        .channel = "xiaozhi", .chat_id = "voice", .correlation_id = work->correlation
    };
    esp_err_t err = emit_turn(work->host, &ctx, work->id, work->text);
    work->control.complete(err, work->control.complete_ctx);
    atomic_fetch_sub(&work->host->workers, 1);
    free(work->text);
    free(work);
    return NULL;
}

esp_err_t agent_host_session_input_async(agent_host_handle_t host, const claw_execution_context_t *ctx,
                                         uint32_t id, uint32_t request, const char *text,
                                         const agent_host_input_control_t *control)
{
    assert(!request && control->exclusive);
    if (!strcmp(text, "busy")) {
        return AGENT_HOST_ERR_BUSY;
    }
    turn_fixture_t *work = calloc(1, sizeof(*work));
    assert(work);
    work->text = strdup(text);
    work->host = host;
    work->control = *control;
    work->id = id;
    strlcpy(work->correlation, ctx->correlation_id, sizeof(work->correlation));
    atomic_fetch_add(&host->workers, 1);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, fixture_stream, work));
    assert(!pthread_detach(thread));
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

static void register_local(claw_lua_runtime_handle_t runtime, const char *path, const char *description)
{
    char code[1024];
    snprintf(code, sizeof(code), "local v = require('xiaozhi')\n"
             "assert(v.register_script{name='echo',path='%s',description='回显',async=true,parameters={"
             "n={type='integer',required=true,description='%s'},"
             "wait={type='boolean',description='等待取消'}}})\n"
             "return true", path, description);
    run_config(runtime, CLAW_EXECUTION_CONSOLE, code);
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

static void discovery(claw_lua_runtime_handle_t runtime, claw_xiaozhi_handle_t s, xz_transport_t net, const char *path)
{
    assert(claw_xiaozhi_register_script(s, XZ_LUA_RUN, "reserved", path, WAIT_MS) == ESP_ERR_INVALID_ARG);
    assert(claw_xiaozhi_register_script(s, "legacy", "inline", path, WAIT_MS) == ESP_OK);
    s->status.mqtt_connected = true;
    register_local(runtime, path, "整数");
    assert(s->refresh_tools);
    s->refresh_tools = false;
    register_local(runtime, path, "数值");
    assert(s->refresh_tools);
    s->refresh_tools = false;
    register_local(runtime, path, "数值");
    assert(!s->refresh_tools);
    cJSON *idle = cJSON_Parse("{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}");
    assert(xz_tools_discovery(s, net, idle) == ESP_OK);
    const cJSON *list = member(member(member(net->reply, "payload"), "result"), "tools");
    const cJSON *ask = member(tool(list, XZ_ASK_AGENT), "inputSchema");
    assert(member(member(ask, "properties"), "claw_session_id") && cJSON_GetArraySize(member(ask, "required")) == 1);
    const cJSON *sessions = member(tool(list, XZ_AGENT_SESSIONS), "inputSchema");
    assert(cJSON_GetArraySize(member(member(member(sessions, "properties"), "action"), "enum")) == 3);
    const cJSON *exec = member(tool(list, XZ_LUA_EXEC), "inputSchema");
    assert(member(member(exec, "properties"), "yield_time_ms") && !member(member(exec, "properties"), "code"));
    assert(tool(list, XZ_LUA_RUN) && tool(list, XZ_LUA_JOBS) && tool(list, XZ_LUA_STOP));
    const cJSON *run = tool(list, XZ_LUA_RUN);
    const char *desc = xz_string(run, "description");
    assert(strstr(desc, "job_id"));
    assert(!strstr(desc, path) && !strstr(desc, "legacy"));
    const cJSON *selector = member(member(member(run, "inputSchema"), "properties"), "script");
    assert(!member(selector, "enum") && !strcmp(xz_string(selector, "type"), "string"));
    const cJSON *schema = member(tool(list, "echo"), "inputSchema");
    assert(!strcmp(xz_string(member(member(schema, "properties"), "n"), "type"), "integer"));
    assert(!strcmp(cJSON_GetArrayItem(member(schema, "required"), 0)->valuestring, "n"));
    assert(cJSON_IsFalse(member(schema, "additionalProperties")));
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
    if (!strcmp(name, XZ_LUA_RUN)) {
        assert(net->reply);
    }
    while (!net->reply) {
        assert(xz_tools_poll(t, net) == ESP_OK);
        usleep(1000);
    }
    cJSON *payload = member(net->reply, "payload");
    assert(member(payload, "id")->valueint == id);
    return payload;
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

static void wait_task(claw_xiaozhi_handle_t s, xz_task_kind_t kind, uint32_t id, xz_task_phase_t phase)
{
    xz_task_result_t snap = {0};
    do {
        usleep(1000);
        assert(xz_task_get(s, kind, id, false, &snap) == ESP_OK);
    } while (snap.phase < XZ_TASK_DONE);
    if (snap.phase != phase) {
        fprintf(stderr, "task %u (%s): expected %s, got %s: %s\n", id, snap.script, xz_task_phase_name(phase),
                xz_task_phase_name(snap.phase), xz_task_text(&snap));
    }
    xz_task_drop_payload(&snap);
    assert(snap.phase == phase);
}

static void published_scripts(claw_lua_runtime_handle_t runtime, claw_xiaozhi_handle_t s, xz_transport_t net, const char *draft)
{
    char code[2200];
    snprintf(code, sizeof(code),
             "local x = require('xiaozhi'); local p = '%s'; "
             "local spec={name='published_echo',description='echo',path=p,async=true,"
             "parameters={n={type='integer',description='input',required=true}}}; "
             "local function write(v) local f <close> = assert(io.open(p,'w')); assert(f:write(v)) end; "
             "write('return args.n'); assert(x.publish_script(spec).revision==1); "
             "spec.arguments={n='wrong'}; local bad,e=x.publish_script(spec); assert(not bad and e.code=='invalid_arguments'); "
             "spec.description=string.rep('x',200); spec.arguments=nil; bad,e=x.publish_script(spec); assert(not bad and e.code=='tool_too_large'); "
             "spec.description='echo'; spec.arguments={n=21}; local r=assert(x.publish_script(spec)); "
             "assert(r.revision==1 and r.status=='published' and r.parameters.n.required); "
             "assert(r.direct_call.name==spec.name and r.direct_call.arguments.n==21); "
             "assert(r.async_call.name=='lua_run' and r.async_call.arguments.script==spec.name and r.async_call.arguments.args.n==21); "
             "write('return args.n+1'); assert(x.publish_script(spec).revision==2); "
             "write('return )'); local ok,err=x.publish_script(spec); assert(not ok and err.code=='invalid_script'); "
             "assert(os.remove(p)); return true", draft);
    s->running = true;
    xz_tools_t t;
    assert(xz_tools_open(s, &t) == ESP_OK);
    run_config(runtime, CLAW_EXECUTION_MODEL, code);
    run_config(runtime, CLAW_EXECUTION_MCP,
               "local x=require('xiaozhi'); for _,fn in ipairs({x.publish_script,x.list_scripts,x.unpublish_script}) do "
               "local ok,e=fn({}); assert(not ok and e.code=='not_allowed') end; return true");
    xz_script_t *previous;
    char *source;
    previous = xz_script_acquire(s->published, "published_echo");
    assert(previous && xz_store_read(s->published, previous, &source) == ESP_OK);
    assert(previous && previous->revision == 2);
    uint32_t revision = 0;
    xz_parameters_t inputs = {.async = previous->async, .count = previous->parameter_count};
    memcpy(inputs.fields, previous->fields, inputs.count * sizeof(*inputs.fields));
    assert(xz_script_publish(s->published, previous->name, previous->description, "return 2 * args.n", previous->timeout_ms,
                             &inputs, &revision) == ESP_OK && revision == 3);
    assert(!strcmp(source, "return args.n+1"));
    free(source);
    xz_script_release(previous);
    snprintf(code, sizeof(code), "local f=io.open('%s/0.tool','w'); assert(not f); return true", s->published->script_store_dir);
    run_config(runtime, CLAW_EXECUTION_MCP, code);
    assert(xz_tools_notify(t, net, "voice") == ESP_OK);
    assert(!strcmp(xz_string(member(net->reply, "payload"), "method"), "notifications/tools/list_changed"));
    assert(!strcmp(answer(call(t, net, 101, "published_echo", "{\"n\":21}")), "42"));
    assert(member(call(t, net, 102, "published_echo", "{}"), "error"));
    xz_tools_close(t);
    s->running = false;
}

static void pending_reads(claw_xiaozhi_handle_t s, xz_transport_t net)
{
    xz_tools_t tools;
    assert(xz_tools_open(s, &tools) == ESP_OK);
    caller = pthread_self();
    const char *args = "{\"script\":\"published_echo\",\"args\":{\"n\":2}}";
    for (int timeout = 0; timeout < 2; ++timeout) {
        atomic_store(&reading, false);
        atomic_store(&pause_read, true);
        int task = receipt(call(tools, net, 10 + timeout, XZ_LUA_RUN, args), "running");
        for (int ms = 0; ms < WAIT_MS && !atomic_load(&reading); ++ms) {
            usleep(1000);
        }
        assert(atomic_load(&reading));
        cJSON *page = cJSON_CreateObject();
        assert(xz_add_tool_list(s, NULL, page) == ESP_OK && member(page, "tools"));
        cJSON_Delete(page);
        xz_task_result_t view = {0};
        assert(xz_task_get(s, XZ_LUA, task, !timeout, &view) == ESP_OK);
        assert(view.phase == (timeout ? XZ_TASK_RUNNING : XZ_TASK_CANCELLING));
        xz_task_drop_payload(&view);
        if (timeout) {
            host_advance_time((int64_t)XZ_TOOL_MAX_TIMEOUT_MS * 1000 + 1);
        }
        atomic_store(&pause_read, false);
        wait_task(s, XZ_LUA, task, timeout ? XZ_TASK_TIMEOUT : XZ_TASK_CANCELLED);
    }
    xz_tools_close(tools);
}

static void catalogue_pages(claw_lua_runtime_handle_t runtime, claw_xiaozhi_handle_t s, xz_transport_t net, const char *gate)
{
    enum { SCRIPT_COUNT = 40 };
    xz_parameters_t fields = {.async = true, .count = XZ_PARAM_LIMIT};
    for (size_t i = 0; i < fields.count; ++i) {
        xz_parameter_t *field = &fields.fields[i];
        snprintf(field->name, sizeof(field->name), "input_%u", (unsigned)i);
        strcpy(field->type, "integer");
        memset(field->description, 'x', sizeof(field->description) - 1);
    }
    uint32_t revision;
    for (int i = 0; i < SCRIPT_COUNT; ++i) {
        char name[XZ_TOOL_NAME], code[32];
        snprintf(name, sizeof(name), "page_tool_%d", i);
        snprintf(code, sizeof(code), "return %d", i);
        assert(xz_script_publish(s->published, name, "分页工具", code, WAIT_MS, &fields, &revision) == ESP_OK && revision == 1);
    }
    cJSON *request = cJSON_Parse("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{}}");
    cJSON *params = member(request, "params");
    xz_tools_t t;
    assert(xz_tools_open(s, &t) == ESP_OK);
    int pages = 0, seen = 0;
    char last[XZ_TOOL_NAME], stale[48] = {0};
    for (;;) {
        assert(xz_tools_message(t, net, "voice", request) == ESP_OK);
        const cJSON *result = member(member(net->reply, "payload"), "result");
        const cJSON *list = member(result, "tools"), *item;
        char *json = cJSON_PrintUnformatted(list);
        assert(json && strlen(json) <= 14 * 1024);
        cJSON_free(json);
        cJSON_ArrayForEach(item, list) {
            const char *name = xz_string(item, "name");
            int number;
            if (sscanf(name, "page_tool_%d", &number) == 1) {
                assert(number == seen++);
                strlcpy(last, name, sizeof(last));
            }
        }
        ++pages;
        const char *next = xz_string(result, "nextCursor");
        if (!next) {
            break;
        }
        assert(pages <= SCRIPT_COUNT);
        strlcpy(stale, next, sizeof(stale));
        cJSON_DeleteItemFromObject(params, "cursor");
        assert(cJSON_AddStringToObject(params, "cursor", next));
    }
    assert(pages > 1 && seen == SCRIPT_COUNT);
    assert(atoi(answer(call(t, net, 500, last, "{}"))) == SCRIPT_COUNT - 1);
    run_config(runtime, CLAW_EXECUTION_MODEL,
               "local x=require('xiaozhi'); local cursor,count=nil,0; repeat local p=assert(x.list_scripts(cursor)); "
               "for _,s in ipairs(p.scripts) do if s.name:match('^page_tool_') then count=count+1; "
               "assert(s.revision==1 and s.async and s.description=='分页工具') end end; cursor=p.next_cursor until not cursor; "
               "assert(count==40 and x.unpublish_script('page_tool_0')); "
               "local v,e=x.unpublish_script('read_device_status'); assert(not v and e.code=='not_found'); return true");
    cJSON_DeleteItemFromObject(params, "cursor");
    assert(cJSON_AddStringToObject(params, "cursor", stale));
    assert(xz_tools_message(t, net, "voice", request) == ESP_OK && member(member(net->reply, "payload"), "error"));
    cJSON_Delete(request);
    assert(member(call(t, net, 501, "page_tool_0", "{}"), "error"));

    // An admitted job keeps its code across replacement and removal of its record.
    char source[512];
    snprintf(source, sizeof(source), "while true do local f=io.open('%s','r'); if f then f:close(); break end end; return 1", gate);
    assert(xz_script_publish(s->published, last, "gate", source, WAIT_MS, &fields, &revision) == ESP_OK);
    size_t index_bytes = s->published->script_bytes;
    char args[128];
    snprintf(args, sizeof(args), "{\"script\":\"%s\"}", last);
    int task = receipt(call(t, net, 502, XZ_LUA_RUN, args), "running");
    assert(xz_script_publish(s->published, last, "gate", "return 2", WAIT_MS, &fields, &revision) == ESP_OK);
    assert(s->published->script_bytes == index_bytes && !strcmp(answer(call(t, net, 503, last, "{}")), "2"));
    disk_full = true;
    assert(xz_script_publish(s->published, last, "gate", "return 3", WAIT_MS, &fields, &revision) == XZ_ERR_STORAGE_FULL);
    disk_full = false;
    assert(!strcmp(answer(call(t, net, 504, last, "{}")), "2"));
    assert(xz_script_unpublish(s->published, last) == ESP_OK);
    FILE *file = fopen(gate, "w");
    assert(file && !fclose(file));
    wait_task(s, XZ_LUA, task, XZ_TASK_DONE);
    xz_task_result_t done = {0};
    assert(xz_task_get(s, XZ_LUA, task, false, &done) == ESP_OK && !strcmp(xz_task_text(&done), "1"));
    xz_task_drop_payload(&done);
    // Budget exhaustion leaves the accepted entries usable, and removal frees capacity.
    char name[XZ_TOOL_NAME];
    unsigned added = 0;
    for (;;) {
        snprintf(name, sizeof(name), "budget_%u", added);
        esp_err_t err = xz_script_publish(s->published, name, "capacity", "return 42", WAIT_MS, &fields, &revision);
        if (err == XZ_ERR_INDEX_FULL) {
            break;
        }
        assert(err == ESP_OK && ++added < CONFIG_XIAOZHI_SCRIPT_INDEX_BYTES / sizeof(xz_script_t));
    }
    assert(added && !xz_script_acquire(s->published, name));
    assert(xz_script_unpublish(s->published, "budget_0") == ESP_OK);
    assert(xz_script_publish(s->published, name, "capacity", "return 42", WAIT_MS, &fields, &revision) == ESP_OK);
    assert(xz_script_unpublish(s->published, name) == ESP_OK);
    for (unsigned i = 1; i < added; ++i) {
        snprintf(name, sizeof(name), "budget_%u", i);
        assert(xz_script_unpublish(s->published, name) == ESP_OK);
    }
    xz_tools_close(t);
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
    int id = receipt(call(t, net, rpc, XZ_ASK_AGENT, "{\"text\":\"private result\"}"), "running");
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, XZ_AGENT, id, XZ_TASK_DONE);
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
    assert(!xz_task_take_hint(s, XZ_AGENT, "different"));
    send_hint(t, net);
    char hint[48];
    assert(s->status.agent_hint_id == (uint32_t)id && !s->status.agent_hint_read);
    snprintf(hint, sizeof(hint), XZ_AGENT_HINT " %d", id);
    assert(!strcmp(xz_string(net->reply, "type"), "listen"));
    assert(!strcmp(xz_string(net->reply, "state"), "detect"));
    assert(!strcmp(xz_string(net->reply, "session_id"), "voice"));
    assert(!strcmp(xz_string(net->reply, "text"), hint) && xz_tools_hint_echo(t, hint));
    xz_chat_begin(s, NULL);
    assert(cJSON_IsTrue(member(member(call(t, net, 2, XZ_ASK_AGENT, "{\"text\":\"redo\"}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(call(t, net, 3, XZ_GET_AGENT, "{\"task_id\":999}"), "result"), "isError")));
    cJSON *rpc = call(t, net, 4, XZ_GET_AGENT, "{}");
    assert(receipt(rpc, "done") == id && strstr(answer(rpc), "private result"));
    assert(s->status.agent_hint_read);
    xz_chat_reply(s, "result");
    assert(s->chat->latest == 2 && !strcmp(s->chat->turns[0].reply, "working"));
    assert(!*s->chat->turns[1].user && !strcmp(s->chat->turns[1].reply, "result"));
    assert(!xz_tools_hint_echo(t, "user request"));
    xz_tools_on_listen(t);
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));

    id = background(s, t, net, 5);
    net->drop = true;
    send_hint(t, net);
    net->drop = false;
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));
    assert(receipt(call(t, net, 6, XZ_GET_AGENT, "{}"), "done") == id);

    id = background(s, t, net, 7);
    assert(receipt(call(t, net, 8, XZ_GET_AGENT, "{}"), "done") == id);
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));

    id = background(s, t, net, 9);
    host_advance_time(XZ_TASK_HINT_MS * 1000LL);
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));
    assert(receipt(call(t, net, 10, XZ_GET_AGENT, "{}"), "done") == id);

    id = background(s, t, net, 11);
    xz_tools_close(t);
    s->running = false;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));
    assert(receipt(call(t, net, 1, XZ_GET_AGENT, "{}"), "done") == id);
    assert(!s->status.agent_hint_id && !s->status.agent_hint_read);

    atomic_store(&net->bridge.agent->wait, true);
    id = receipt(call(t, net, 2, XZ_ASK_AGENT, "{\"text\":\"cancel me\"}"), "running");
    char args[32];
    snprintf(args, sizeof(args), "{\"task_id\":%d}", id);
    assert(receipt(call(t, net, 3, XZ_CANCEL_AGENT, args), "cancelling") == id);
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, XZ_AGENT, id, XZ_TASK_CANCELLED);
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));

    atomic_store(&net->bridge.agent->wait, true);
    id = receipt(call(t, net, 4, XZ_ASK_AGENT, "{\"text\":\"fail\"}"), "running");
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, XZ_AGENT, id, XZ_TASK_FAILED);
    send_hint(t, net);
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));
    snprintf(args, sizeof(args), "{\"task_id\":%d}", id);
    rpc = call(t, net, 5, XZ_GET_AGENT, args);
    assert(cJSON_IsTrue(member(member(rpc, "result"), "isError")));
    assert(strstr(xz_string(cJSON_GetArrayItem(member(member(rpc, "result"), "content"), 0), "text"), "failed"));
    xz_tools_close(t);
    s->running = false;
}

static void job_args(claw_xiaozhi_handle_t s, int task, char *query, bool stop)
{
    xz_task_result_t snap = {0};
    assert(xz_task_get(s, XZ_LUA, task, false, &snap) == ESP_OK);
    snprintf(query, 100, "{%s\"job_id\":\"%s\"}", stop ? "" : "\"action\":\"get\",", snap.job_id);
    xz_task_drop_payload(&snap);
}

static void failures(claw_xiaozhi_handle_t s, xz_tools_t t, xz_transport_t net, const char *wait)
{
    char query[100];
    int id = receipt(call(t, net, 30, XZ_LUA_RUN, wait), "running");
    host_advance_time((XZ_TOOL_TIMEOUT_MS + 1) * 1000);
    wait_task(s, XZ_LUA, id, XZ_TASK_TIMEOUT);
    job_args(s, id, query, false);
    assert(receipt(call(t, net, 31, XZ_LUA_JOBS, query), "timeout") == id);
    const char *cases[] = {"{\"script\":\"echo\",\"args\":{\"n\":-1}}", "{\"script\":\"echo\",\"args\":{\"n\":0}}"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        id = receipt(call(t, net, 32 + i, XZ_LUA_RUN, cases[i]), NULL);
        wait_task(s, XZ_LUA, id, i ? XZ_TASK_DONE : XZ_TASK_FAILED);
        job_args(s, id, query, false);
        cJSON *body = cJSON_Parse(answer(call(t, net, 40 + i, XZ_LUA_JOBS, query)));
        assert(!member(body, "result") && !member(body, "result_ref"));
        if (i) {
            assert(!strcmp(xz_string(body, "status"), "done") && !member(body, "error"));
            assert(!strcmp(xz_string(body, "delivery_error"), "result_too_large"));
        } else {
            assert(!strcmp(xz_string(body, "status"), "failed") && xz_string(body, "error"));
        }
        cJSON_Delete(body);
    }
    // A synchronous call by name must not expose a private result path or
    // turn a completed action into a request to retry it.
    const char *large = answer(call(t, net, 42, "echo", "{\"n\":0}"));
    assert(!strstr(large, "result_ref") && !strstr(large, ".json"));
    cJSON *receipt = cJSON_Parse(large);
    assert(!strcmp(xz_string(receipt, "status"), "done"));
    assert(!strcmp(xz_string(receipt, "delivery_error"), "result_too_large"));
    cJSON_Delete(receipt);
}

static void adaptive_lua(claw_xiaozhi_handle_t s, xz_transport_t net, const char *gate)
{
    xz_tools_t t;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    const char *bad[] = {
        "{\"script\":\"echo\",\"code\":\"return true\"}",
        "{\"script\":\"echo\",\"args\":{\"n\":1},\"path\":\"/system/test.lua\"}",
        "{\"script\":\"echo\",\"args\":{\"n\":1},\"timeout_ms\":0}",
        "{\"script\":\"echo\",\"args\":{\"n\":1},\"timeout_ms\":120001}",
        "{\"script\":\"echo\",\"args\":{\"n\":1},\"yield_time_ms\":-1}",
        "{\"script\":\"legacy\",\"yield_time_ms\":1}"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        assert(member(call(t, net, 10, XZ_LUA_EXEC, bad[i]), "error"));
    }
    assert(member(call(t, net, 11, XZ_LUA_RUN, "{\"script\":\"legacy\"}"), "error"));
    assert(!s->status.lua_calls);

    cJSON *body = cJSON_Parse(answer(call(t, net, 12, XZ_LUA_EXEC, "{\"script\":\"echo\",\"args\":{\"n\":4},\"yield_time_ms\":0}")));
    assert(!strcmp(xz_string(body, "status"), "done") && member(body, "value")->valueint == 4);
    cJSON_Delete(body);
    assert(!xz_task_take_hint(s, XZ_LUA, "voice"));

    char source[512];
    snprintf(source, sizeof(source), "print('started'); while true do local f=io.open('%s','r'); if f then f:close(); break end end; return 42", gate);
    uint32_t revision;
    xz_parameters_t fields = {.async = true};
    assert(xz_script_publish(s->published, "delayed", "wait for file", source, WAIT_MS, &fields, &revision) == ESP_OK);
    const char *args = "{\"script\":\"delayed\",\"yield_time_ms\":1}";
    body = cJSON_Parse(answer(call(t, net, 13, XZ_LUA_EXEC, args)));
    assert(!strcmp(xz_string(body, "status"), "running") && cJSON_IsTrue(member(body, "accepted")));
    int task = member(body, "task_id")->valueint;
    char job[sizeof(claw_lua_job_id_t)], query[128];
    assert(strlcpy(job, xz_string(body, "job_id"), sizeof(job)) == sizeof(job) - 1);
    cJSON_Delete(body);
    assert(receipt(call(t, net, 13, XZ_LUA_EXEC, args), "running") == task && s->status.lua_calls == 2);
    assert(member(call(t, net, 13, XZ_LUA_EXEC, "{\"script\":\"delayed\",\"yield_time_ms\":2}"), "error"));
    assert(member(call(t, net, 13, XZ_LUA_RUN, "{\"script\":\"delayed\"}"), "error"));
    assert(s->status.lua_calls == 2);
    assert(strstr(answer(call(t, net, 14, XZ_LUA_JOBS, "{\"action\":\"list\"}")), job));
    snprintf(query, sizeof(query), "{\"action\":\"get\",\"job_id\":\"%s\"}", job);
    for (int i = 0; i < 16; ++i) {
        assert(receipt(call(t, net, 100 + i, XZ_LUA_JOBS, query), "running") == task);
    }
    assert(receipt(call(t, net, 13, XZ_LUA_EXEC, args), "running") == task && s->status.lua_calls == 2);
    FILE *file = fopen(gate, "w");
    assert(file && !fclose(file));
    wait_task(s, XZ_LUA, task, XZ_TASK_DONE);
    assert(!xz_task_take_hint(s, XZ_LUA, "other"));
    send_hint(t, net);
    char hint[48];
    snprintf(hint, sizeof(hint), XZ_LUA_HINT " %s", job);
    assert(!strcmp(xz_string(net->reply, "text"), hint) && xz_tools_hint_echo(t, hint));
    assert(cJSON_IsTrue(member(member(call(t, net, 16, XZ_GET_AGENT, "{}"), "result"), "isError")));
    assert(receipt(call(t, net, 17, XZ_LUA_JOBS, query), "done") == task);
    xz_tools_on_listen(t);
    assert(!xz_task_take_hint(s, XZ_LUA, "voice"));
    body = cJSON_Parse(answer(call(t, net, 18, XZ_LUA_JOBS, query)));
    assert(member(body, "value")->valueint == 42);
    cJSON_Delete(body);
    snprintf(query, sizeof(query), "{\"action\":\"tail\",\"job_id\":\"%s\",\"since_seq\":\"0\"}", job);
    body = cJSON_Parse(answer(call(t, net, 19, XZ_LUA_JOBS, query)));
    assert(body && !strcmp(xz_string(body, "job_id"), job) && strstr(xz_string(body, "log"), "started"));
    cJSON_Delete(body);
    assert(remove(gate) == 0);
    assert(xz_script_unpublish(s->published, "delayed") == ESP_OK);

    const char *wait = "{\"script\":\"echo\",\"args\":{\"n\":1,\"wait\":true}}";
    body = cJSON_Parse(answer(call(t, net, 20, XZ_LUA_RUN, wait)));
    task = member(body, "task_id")->valueint;
    snprintf(query, sizeof(query), "{\"job_id\":\"%s\"}", xz_string(body, "job_id"));
    cJSON_Delete(body);
    assert(receipt(call(t, net, 21, XZ_LUA_STOP, query), "stopping") == task);
    wait_task(s, XZ_LUA, task, XZ_TASK_CANCELLED);
    assert(!xz_task_take_hint(s, XZ_LUA, "voice"));

    // Waiting for a receipt must never restart the script or extend its deadline.
    begin_call(t, net, 22, "echo", "{\"n\":1,\"wait\":true}");
    assert(!net->reply);
    host_advance_time(2000 * 1000LL);
    assert(xz_tools_poll(t, net) == ESP_OK && !net->reply);
    host_advance_time(1100 * 1000LL);
    assert(xz_tools_poll(t, net) == ESP_OK && net->reply);
    task = receipt(member(net->reply, "payload"), "running");
    host_advance_time((XZ_TOOL_TIMEOUT_MS - 3000) * 1000LL);
    wait_task(s, XZ_LUA, task, XZ_TASK_TIMEOUT);
    job_args(s, task, query, false);
    assert(receipt(call(t, net, 23, XZ_LUA_JOBS, query), "timeout") == task);
    assert(!xz_task_take_hint(s, XZ_LUA, "voice"));
    cJSON *failed = call(t, net, 24, XZ_LUA_EXEC, "{\"script\":\"echo\",\"args\":{\"n\":-1}}");
    assert(cJSON_IsTrue(member(member(failed, "result"), "isError")));

    // Explicit synchronous calls remain owned by the conversation until completion.
    begin_call(t, net, 25, XZ_LUA_EXEC, "{\"script\":\"echo\",\"args\":{\"n\":1,\"wait\":true},\"yield_time_ms\":0}");
    begin_call(t, net, 25, XZ_LUA_EXEC, "{\"script\":\"echo\",\"args\":{\"wait\":true,\"n\":1},\"yield_time_ms\":0}");
    assert(!net->reply);
    begin_call(t, net, 25, XZ_LUA_EXEC, "{\"script\":\"echo\",\"args\":{\"n\":2},\"yield_time_ms\":0}");
    assert(net->reply && member(member(net->reply, "payload"), "error"));
    cJSON_Delete(net->reply);
    net->reply = NULL;
    host_advance_time(3100 * 1000LL);
    assert(xz_tools_poll(t, net) == ESP_OK && !net->reply);
    xz_tools_close(t);
    wait_task(s, XZ_DIRECT, 0, XZ_TASK_CANCELLED);
    s->running = false;
}

static void conversation(claw_xiaozhi_handle_t s, xz_transport_t net)
{
    xz_tools_t t;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    const char *invalid[] = {
        "{\"script\":\"legacy\"}", "{\"script\":\"/system/echo.lua\"}", "{\"code\":\"return 1\"}",
        "{\"script\":\"echo\"}", "{\"script\":\"echo\",\"args\":[]}",
        "{\"script\":\"echo\",\"args\":{\"n\":1.5}}", "{\"script\":\"echo\",\"args\":{\"n\":1,\"n\":2}}",
        "{\"script\":\"echo\",\"args\":{\"n\":1,\"other\":false}}",
        "{\"script\":\"echo\",\"args\":{\"n\":1,\"wait\":\"false\"}}"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(member(call(t, net, 1, XZ_LUA_RUN, invalid[i]), "error"));
    }
    assert(member(call(t, net, 2, "echo", "{}"), "error"));
    assert(!s->status.lua_calls);
    const char *wait = "{\"script\":\"echo\",\"args\":{\"wait\":true,\"n\":1}}";
    int id = receipt(call(t, net, 3, XZ_LUA_RUN, wait), "running");
    assert(receipt(call(t, net, 3, XZ_LUA_RUN, wait), "running") == id && s->status.lua_calls == 1);
    assert(cJSON_IsTrue(member(member(call(t, net, 4, XZ_LUA_RUN, wait), "result"), "isError")));
    cJSON *hello = cJSON_Parse(answer(call(t, net, 5, XZ_ASK_AGENT, "{\"text\":\"hello\"}")));
    assert(member(call(t, net, 5, XZ_ASK_AGENT, "{\"text\":\"different\"}"), "error"));
    assert(!strcmp(xz_string(hello, "result"), "hello") && member(hello, "claw_session_id")->valueint == 1);
    cJSON_Delete(hello);
    assert(!xz_task_take_hint(s, XZ_AGENT, "voice"));
    assert(!strcmp(answer(call(t, net, 6, "legacy", "{\"n\":42}")), "42"));
    xz_tools_close(t);
    s->running = false;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    char query[100], stale[100];
    job_args(s, id, stale, false);
    assert(receipt(call(t, net, 1, XZ_LUA_JOBS, stale), "running") == id);
    char by_id[32];
    snprintf(by_id, sizeof(by_id), "{\"task_id\":%d}", id);
    assert(cJSON_IsTrue(member(member(call(t, net, 2, XZ_CANCEL_AGENT, by_id), "result"), "isError")));
    assert(member(call(t, net, 3, XZ_LUA_STOP, "{}"), "error"));
    job_args(s, id, query, true);
    assert(receipt(call(t, net, 4, XZ_LUA_STOP, query), NULL) == id);
    wait_task(s, XZ_LUA, id, XZ_TASK_CANCELLED);
    for (int i = 0; i < XZ_TASK_HISTORY; ++i) {
        int next = receipt(call(t, net, 5 + i, XZ_LUA_RUN, "{\"script\":\"echo\",\"args\":{\"n\":42}}"), NULL);
        wait_task(s, XZ_LUA, next, XZ_TASK_DONE);
        job_args(s, next, query, false);
    }
    cJSON *done = cJSON_Parse(answer(call(t, net, 20, XZ_LUA_JOBS, query)));
    assert(!strcmp(xz_string(done, "script"), "echo"));
    assert(cJSON_IsNumber(member(done, "value")) && member(done, "value")->valueint == 42);
    cJSON_Delete(done);
    assert(cJSON_IsTrue(member(member(call(t, net, 21, XZ_LUA_JOBS, stale), "result"), "isError")));
    failures(s, t, net, wait);
    receipt(call(t, net, 50, XZ_LUA_RUN, wait), "running");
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
    assert(claw_im_catalog_submit(net->bridge.catalog, &first, "from Web", "web-1") == ESP_OK);
    check_session(call(t, net, 1, XZ_GET_AGENT, "{}"), 1, "窗帘");
    assert(claw_im_catalog_create_chat(net->bridge.catalog, "web", "web-ui", "行程", &web) == ESP_OK);
    cJSON *rpc = call(t, net, 2, XZ_AGENT_SESSIONS, "{\"action\":\"list\",\"query\":\"窗\"}");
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
    rpc = call(t, net, 3, XZ_ASK_AGENT, "{\"text\":\"日期?\",\"claw_session_id\":2}");
    int task = receipt(rpc, "running");
    check_session(rpc, 2, "行程");
    assert(net->bridge.sessions->selected == 1);
    check_failed(call(t, net, 4, XZ_ASK_AGENT, "{\"text\":\"busy\"}"), "busy");
    const char *create = "{\"action\":\"create\"}";
    check_session(call(t, net, 5, XZ_AGENT_SESSIONS, create), 3, "");
    check_session(call(t, net, 5, XZ_AGENT_SESSIONS, create), 3, "");
    assert(net->bridge.sessions->selected == 3 && net->bridge.agent->created == 3);
    atomic_store(&net->bridge.agent->wait, false);
    wait_task(s, XZ_AGENT, task, XZ_TASK_DONE);
    check_session(call(t, net, 6, XZ_GET_AGENT, "{}"), 2, "行程");
    check_session(call(t, net, 7, XZ_ASK_AGENT, "{\"text\":\"周二\",\"claw_session_id\":2}"), 2, "行程");
    assert(net->bridge.agent->submitted == 2 && net->bridge.sessions->selected == 3);
    assert(claw_im_catalog_get_by_session_id(net->bridge.catalog, 2, &web) == ESP_OK && !strcmp(web.channel, "web"));
    check_session(call(t, net, 8, XZ_ASK_AGENT, "{\"text\":\"花园\"}"), 3, "花园");
    check_session(call(t, net, 9, XZ_AGENT_SESSIONS, "{\"action\":\"select\",\"claw_session_id\":1}"), 1, "窗帘");
    assert(net->bridge.agent->submitted == 3 && net->bridge.sessions->selected == 1);

    const char *invalid[] = {
        "{\"text\":\"yes\",\"reply_to\":7}", "{\"text\":\"ok\",\"claw_session_id\":0}",
        "{\"text\":\"ok\",\"claw_session_id\":1.5}", "{\"text\":\"ok\",\"claw_session_id\":\"1\"}",
        "{\"text\":\" /session delete 1\"}", "{\"text\":\"ok\",\"text\":\"second\"}"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(member(call(t, net, 10, XZ_ASK_AGENT, invalid[i]), "error"));
    }
    assert(member(call(t, net, 11, XZ_AGENT_SESSIONS, "{\"action\":\"create\",\"text\":\"no\"}"), "error"));
    assert(member(call(t, net, 12, XZ_AGENT_SESSIONS, "{\"action\":\"select\",\"title\":\"窗帘\"}"), "error"));
    check_failed(call(t, net, 13, XZ_ASK_AGENT, "{\"text\":\"deleted?\",\"claw_session_id\":4294967295}"), "failed");
    net->bridge.agent->private_id = 2;
    check_failed(call(t, net, 14, XZ_ASK_AGENT, "{\"text\":\"hidden?\",\"claw_session_id\":2}"), "failed");
    assert(!strstr(answer(call(t, net, 15, XZ_AGENT_SESSIONS, "{\"action\":\"list\"}")), "行程"));
    assert(net->bridge.agent->submitted == 3 && net->bridge.sessions->selected == 1);
    check_failed(call(t, net, 16, XZ_ASK_AGENT, "{\"text\":\"busy\"}"), "busy");
    check_failed(call(t, net, 17, XZ_ASK_AGENT, "{\"text\":\"drop\"}"), "failed");
    rpc = call(t, net, 18, XZ_ASK_AGENT, "{\"text\":\"approve\"}");
    task = receipt(rpc, "needs_approval");
    assert(strstr(answer(rpc), "privileged"));
    check_failed(call(t, net, 19, XZ_ASK_AGENT, "{\"text\":\"yes\"}"), "busy");
    assert(receipt(call(t, net, 20, XZ_GET_AGENT, "{}"), "needs_approval") == task);
    char args[40];
    snprintf(args, sizeof(args), "{\"task_id\":%d}", task);
    receipt(call(t, net, 21, XZ_CANCEL_AGENT, args), "cancelling");
    wait_task(s, XZ_AGENT, task, XZ_TASK_CANCELLED);
    assert(!net->bridge.agent->deleted && net->bridge.agent->cancelled == 1);
    assert(claw_im_catalog_delete_session(net->bridge.catalog, first.id) == ESP_OK);
    check_failed(call(t, net, 22, XZ_ASK_AGENT, "{\"text\":\"gone\",\"claw_session_id\":1}"), "failed");
    check_session(call(t, net, 23, XZ_ASK_AGENT, "{\"text\":\"新话题\"}"), 4, "新话题");
    // Timeouts stop only the owned execution, leaving its binding intact.
    rpc = call(t, net, 24, XZ_ASK_AGENT, "{\"text\":\"timeout\"}");
    if (cJSON_IsFalse(member(member(rpc, "result"), "isError"))) {
        wait_task(s, XZ_AGENT, receipt(rpc, "running"), XZ_TASK_TIMEOUT);
        rpc = call(t, net, 25, XZ_GET_AGENT, "{}");
    }
    check_failed(rpc, "timeout");
    assert(net->bridge.sessions->selected == 4 && net->bridge.agent->deleted == 1);

    // Filters apply before pagination, and identical names retain distinct IDs.
    for (unsigned i = 0; i < 5; i++) {
        check_session(call(t, net, 30 + i, XZ_AGENT_SESSIONS, "{\"action\":\"create\",\"title\":\"日程\"}"), 5 + i, "日程");
    }
    assert(net->bridge.agent->submitted == 4);
    page = cJSON_Parse(answer(call(t, net, 40, XZ_AGENT_SESSIONS, "{\"action\":\"list\",\"query\":\"日程\"}")));
    assert(cJSON_GetArraySize(member(page, "sessions")) == 4 && member(page, "next_cursor")->valueint == 4);
    assert(member(cJSON_GetArrayItem(member(page, "sessions"), 0), "claw_session_id")->valueint == 9);
    cJSON_Delete(page);
    page = cJSON_Parse(answer(call(t, net, 41, XZ_AGENT_SESSIONS, "{\"action\":\"list\",\"query\":\"日程\",\"cursor\":4}")));
    assert(cJSON_GetArraySize(member(page, "sessions")) == 1 && cJSON_IsNull(member(page, "next_cursor")));
    assert(member(cJSON_GetArrayItem(member(page, "sessions"), 0), "claw_session_id")->valueint == 5);
    cJSON_Delete(page);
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
} desktop_host_t;

static void opened(void *ctx, uint32_t generation, const char *id)
{
    desktop_host_t *host = ctx;
    assert(claw_xiaozhi_note_app_opened(host->voice, generation, id));
    ++host->opens;
}

static esp_err_t desktop(void *ctx, const claw_router_native_request_t *request)
{
    desktop_host_t *host = ctx;
    return claw_app_service_desktop_async(host->apps, &(claw_app_desktop_request_t) {
        .arguments = request->event->payload_json, .execution = request->execution,
        .stop_requested = request->stop_requested, .complete = request->complete, .ctx = request->ctx,
        .opened = opened, .opened_ctx = host
    });
}

static void desktop_flow(claw_lua_runtime_handle_t runtime, claw_xiaozhi_handle_t s, xz_transport_t net, const char *root)
{
    const char *name = s->app_tool_name;
    const char *open = "{\"action\":\"open\",\"app_id\":\"game\"}";
    assert(strcmp(name, XZ_DESKTOP_APPS)); // Upgrade retained a published script with the conventional name.
    uint32_t revision;
    assert(xz_script_publish(s->published, name, "reserved", "return 1", WAIT_MS, NULL, &revision) == ESP_ERR_INVALID_ARG);
    xz_tools_t t;
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && s->status.generation == 1);
    assert(xz_tools_open(s, &t) == ESP_OK);
    assert(!strcmp(answer(call(t, net, 1, XZ_DESKTOP_APPS, "{}")), "42"));
    assert(app_registry_init() == ESP_OK && app_registry_add_directory(root) == ESP_OK);
    assert(strstr(answer(call(t, net, 2, name, "{\"action\":\"list\"}")), "\"apps\":[]"));
    install_fixture(root, "game", true, "foreground");
    install_fixture(root, "other", true, "foreground");
    install_fixture(root, "secret", false, "foreground");
    install_fixture(root, "worker", true, "background");
    assert(app_registry_reload() == ESP_OK);
    char entry[512], saved[512];
    snprintf(entry, sizeof(entry), "%s/other/main.lua", root);
    snprintf(saved, sizeof(saved), "%s/other/saved.lua", root);
    assert(rename(entry, saved) == 0);
    cJSON *failed = member(call(t, net, 80, name, "{\"action\":\"open\",\"app_id\":\"other\"}"), "result");
    assert(cJSON_IsTrue(member(failed, "isError")));
    assert(strstr(xz_string(cJSON_GetArrayItem(member(failed, "content"), 0), "text"), "app_unreadable"));
    assert(!s->status.last_opened_app[0]);
    assert(rename(saved, entry) == 0);
    const char *list = answer(call(t, net, 3, name, "{\"action\":\"list\"}"));
    assert(strstr(list, "game") && strstr(list, "other") && strstr(list, "游戏") && !strstr(list, "secret") && !strstr(list, "worker"));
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
    assert(cJSON_IsNull(member(page, "next_cursor")) && cJSON_GetArraySize(member(page, "apps")) == 1);
    cJSON_Delete(page);
    assert(member(call(t, net, 4, name, "{\"action\":\"open\",\"app_id\":\"game\",\"replace\":true}"), "error"));
    assert(cJSON_IsTrue(member(member(call(t, net, 5, name, "{\"action\":\"open\",\"app_id\":\"secret\"}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(call(t, net, 6, name, "{\"action\":\"open\",\"app_id\":\"worker\"}"), "result"), "isError")));
    char rule[512];
    int written = snprintf(rule, sizeof(rule), "{\"id\":\"silence_desktop\",\"match\":{\"source\":\"xiaozhi\","
                           "\"event_type\":\"tool\",\"event_key\":\"%s\"},\"actions\":[{\"type\":\"drop\"}]}", name);
    assert(written > 0 && (size_t)written < sizeof(rule));
    assert(claw_event_router_add_rule_json(s->router, rule) == ESP_OK);
    assert(cJSON_IsTrue(member(member(call(t, net, 81, name, open), "result"), "isError")));
    assert(((desktop_host_t *)s->desktop_ctx)->opens == 0);
    assert(claw_event_router_delete_rule(s->router, "silence_desktop") == ESP_OK);
    assert(strstr(answer(call(t, net, 82, name, "{\"action\":\"status\",\"app_id\":\"game\"}")), "stopped"));
    cJSON *body = cJSON_Parse(answer(call(t, net, 7, name, open)));
    assert(body && !strcmp(xz_string(body, "status"), "started") && !strcmp(s->status.last_opened_app, "game"));
    claw_lua_job_id_t job;
    strlcpy(job, xz_string(body, "job_id"), sizeof(job));
    cJSON_Delete(body);
    assert(strstr(answer(call(t, net, 7, name, open)), "started"));
    assert(member(call(t, net, 7, name, "{\"action\":\"open\",\"app_id\":\"other\"}"), "error"));
    assert(cJSON_IsTrue(member(member(call(t, net, 8, name, "{\"action\":\"open\",\"app_id\":\"other\"}"), "result"), "isError")));
    const char *again = answer(call(t, net, 9, name, open));
    assert(strstr(again, "already_running") && strstr(again, job) && ((desktop_host_t *)s->desktop_ctx)->opens == 2);
    xz_tools_close(t);
    s->running = false;
    // The job keeps its manifest args, display slot and lifetime beyond the voice call and its deadline.
    host_advance_time((int64_t)XZ_TOOL_MAX_TIMEOUT_MS * 1000 + 1);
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
                         "\"apps\":[\"game\"],\"parameters\":{\"volume\":{\"type\":\"integer\",\"required\":true}}}}}", file) >= 0 && !fclose(file));
    assert(app_registry_reload() == ESP_OK);
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK && xz_tools_open(s, &t) == ESP_OK);
    assert(!claw_xiaozhi_note_app_opened(s, 1, "stale"));
    const char *description = answer(call(t, net, 1, name, "{\"action\":\"describe\",\"app_id\":\"player\"}"));
    assert(strstr(description, "Set volume") && !strstr(description, "private") && !strstr(description, "game"));
    const char *status = "{\"action\":\"status\",\"app_id\":\"player\"}";
    const char *close = "{\"action\":\"close\",\"app_id\":\"player\"}";
    const char *set = "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"set\",\"payload\":{\"volume\":50}}";
    assert(cJSON_IsTrue(member(member(call(t, net, 2, name, "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"private\"}"), "result"), "isError")));
    assert(cJSON_IsTrue(member(member(call(t, net, 3, name, "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"pause\"}"), "result"), "isError")));
    assert(member(call(t, net, 4, name, "{\"action\":\"invoke\",\"app_id\":\"player\",\"command\":\"set\"}"), "error"));
    assert(strstr(answer(call(t, net, 5, name, status)), "stopped"));
    for (int retry = 0; retry < 2; ++retry) {
        body = cJSON_Parse(answer(call(t, net, 6, name, set)));
        assert(body && member(body, "volume")->valueint == 50 && member(body, "count")->valueint == 1);
        cJSON_Delete(body);
    }
    assert(strstr(answer(call(t, net, 7, name, status)), "ready"));
    assert(strstr(answer(call(t, net, 8, name, "{\"action\":\"open\",\"app_id\":\"player\",\"wait_ready\":true}")), "ready"));
    assert(strstr(answer(call(t, net, 9, name, set)), "\"count\":2"));
    body = cJSON_Parse(answer(call(t, net, 10, name, close)));
    assert(!strcmp(xz_string(body, "status"), "stopping"));
    strlcpy(job, xz_string(body, "job_id"), sizeof(job));
    cJSON_Delete(body);
    const claw_execution_context_t host = {.source = CLAW_EXECUTION_SERVICE, .principal = "launcher"};
    assert(claw_lua_runtime_wait(runtime, job, &host, WAIT_MS, &snap) == ESP_OK);
    assert(snap.status == CLAW_LUA_JOB_STOPPED);
    claw_lua_runtime_snapshot_free(&snap);
    assert(strstr(answer(call(t, net, 11, name, status)), "stopped"));
    assert(claw_app_service_start(((desktop_host_t *)s->desktop_ctx)->apps, "game", NULL, false, &host, job) == ESP_OK);
    assert(cJSON_IsTrue(member(member(call(t, net, 12, name, "{\"action\":\"close\",\"app_id\":\"game\"}"), "result"), "isError")));
    assert(claw_lua_runtime_cancel(runtime, job, &host) == ESP_OK);
    assert(claw_lua_runtime_wait(runtime, job, &host, WAIT_MS, &snap) == ESP_OK);
    claw_lua_runtime_snapshot_free(&snap);
    xz_tools_close(t);
    s->running = false;
    app_registry_deinit();
    cJSON_Delete(net->reply);
    net->reply = NULL;
}

// Exercise the real rule snapshot. Override a registered script and block
// session creation. Neither the wrapper nor the native command can bypass it.
static void routed_tools(claw_xiaozhi_handle_t s, xz_transport_t net, struct agent_host_t *agent, const char *path,
                         claw_lua_runtime_handle_t runtime, size_t job_slots)
{
    FILE *file = fopen(path, "w");
    assert(file && fputs("return args.n + 1", file) >= 0 && !fclose(file));
    char rule[768];
    int length = snprintf(rule, sizeof(rule),
                          "{\"id\":\"override\",\"match\":{\"source\":\"xiaozhi\",\"event_type\":\"tool\","
                          "\"event_key\":\"echo\"},\"actions\":[{\"type\":\"run_script\",\"reply\":true,"
                          "\"input\":{\"path\":\"%s\",\"args\":\"{{event.payload}}\"}}]}", path);
    assert(length > 0 && (size_t)length < sizeof(rule));
    assert(claw_event_router_add_rule_json(s->router, rule) == ESP_OK);
    assert(claw_event_router_add_rule_json(s->router,
                                           "{\"id\":\"block\",\"match\":{\"source\":\"xiaozhi\",\"event_type\":\"tool\","
                                           "\"event_key\":\"agent_sessions\"},\"actions\":[{\"type\":\"drop\"}]}") == ESP_OK);
    xz_tools_t tools;
    assert(xz_tools_open(s, &tools) == ESP_OK);
    assert(!strcmp(answer(call(tools, net, 301, "echo", "{\"n\":8}")), "9"));
    cJSON *body = cJSON_Parse(answer(call(tools, net, 302, XZ_LUA_EXEC, "{\"script\":\"echo\",\"args\":{\"n\":9}}")));
    assert(member(body, "value")->valueint == 10);
    claw_lua_job_id_t job;
    assert(strlcpy(job, xz_string(body, "job_id"), sizeof(job)) == sizeof(job) - 1);
    const claw_execution_context_t ctx = {
        .source = CLAW_EXECUTION_MCP, .principal = "xiaozhi", .session_id = s->status.generation
    };
    char *reply = NULL;
    assert(claw_event_router_reply_result(s->router, job, &ctx, &reply) == ESP_OK);
    free(reply);
    cJSON_Delete(body);
    // The public job is an event ID. Match the native job through the owner,
    // then verify that all three services handed off the same immutable value.
    xz_task_result_t snapshot = {0};
    assert(xz_lua_select(s, job, false, &snapshot) == ESP_OK && snapshot.payload);
    char *list = NULL;
    assert(claw_lua_runtime_list(runtime, &ctx, &list) == ESP_OK);
    cJSON *jobs = cJSON_Parse(list), *row;
    claw_lua_runtime_buffer_free(list);
    claw_lua_job_id_t native_id = {0};
    cJSON_ArrayForEach(row, jobs) {
        const char *id = xz_string(row, "job_id");
        claw_result_handle_t result = NULL;
        if (claw_lua_runtime_acquire_result(runtime, id, &ctx, &result) == ESP_OK) {
            if (result == snapshot.payload) {
                strlcpy(native_id, id, sizeof(native_id));
            }
            claw_result_release(result);
        }
    }
    cJSON_Delete(jobs);
    assert(*native_id && !strcmp(xz_task_text(&snapshot), "10"));
    xz_task_drop_payload(&snapshot);
    unsigned before = atomic_load(&agent->created);
    cJSON *result = member(call(tools, net, 303, XZ_AGENT_SESSIONS, "{\"action\":\"create\"}"), "result");
    assert(cJSON_IsTrue(member(result, "isError")) && atomic_load(&agent->created) == before);
    host_advance_time(301LL * 1000000);
    assert(claw_event_router_reply_result(s->router, job, &ctx, &reply) == ESP_ERR_NOT_FOUND);
    for (size_t i = 0; i <= job_slots; ++i) {
        run_config(runtime, CLAW_EXECUTION_SERVICE, "return false");
    }
    claw_result_handle_t gone = NULL;
    assert(claw_lua_runtime_acquire_result(runtime, native_id, &ctx, &gone) == ESP_ERR_NOT_FOUND);
    char query[128];
    snprintf(query, sizeof(query), "{\"action\":\"get\",\"job_id\":\"%s\"}", job);
    body = cJSON_Parse(answer(call(tools, net, 304, s->methods[XZ_JOBS], query)));
    assert(!strcmp(xz_string(body, "status"), "done") && member(body, "value")->valueint == 10);
    cJSON_Delete(body);
    // Readers can still finish after the voice history advances.
    assert(xz_lua_select(s, job, false, &snapshot) == ESP_OK);
    assert(!strcmp(answer(call(tools, net, 305, "echo", "{\"n\":10}")), "11"));
    assert(!strcmp(xz_task_text(&snapshot), "10"));
    xz_task_drop_payload(&snapshot);
    xz_tools_close(tools);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    char results[256], path[256], store[256], draft[256];
    snprintf(store, sizeof(store), "%s/xiaozhi_tools", argv[1]);
    snprintf(draft, sizeof(draft), "%s/draft.lua", argv[1]);
    snprintf(results, sizeof(results), "%s/results", argv[1]);
    snprintf(path, sizeof(path), "%s/echo.lua", argv[1]);
    FILE *file = fopen(path, "w");
    assert(file && fprintf(file, "if args.wait then while true do end end\n"
                           "if args.n < 0 then return nil, {code='negative', message='negative n'} end\n"
                           "if args.n == 0 then return string.rep('x', %d) end\nreturn args.n", XZ_TOOL_RESULT_BYTES) > 0);
    assert(!fclose(file));
    const claw_lua_runtime_config_t config = {
        .max_jobs = 8, .max_concurrent = 4, .max_script_bytes = 65536, .max_args_bytes = 16384, .max_vm_bytes = 512 * 1024,
        .max_result_bytes = 32768, .max_inline_result_bytes = 8192, .log_bytes = 256, .result_storage_bytes = 32768,
        .result_ttl_seconds = 600, .task_stack_bytes = 16384, .max_nested_depth = 4, .default_timeout_ms = WAIT_MS,
        .system_root = "/system", .data_root = argv[1], .results_dir = results, .private_dir = store
    };
    claw_lua_runtime_handle_t lua;
    assert(claw_lua_runtime_create(&config, &lua) == ESP_OK);
    char rules[256];
    snprintf(rules, sizeof(rules), "%s/rules.json", argv[1]);
    file = fopen(rules, "w");
    assert(file && fputs("[]", file) >= 0 && !fclose(file));
    claw_event_router_config_t options = CLAW_EVENT_ROUTER_DEFAULT_CONFIG();
    options.runtime = lua;
    options.rules_path = rules;
    claw_event_router_handle_t router;
    assert(claw_event_router_create(&options, &router) == ESP_OK);
    assert(claw_event_router_start(router) == ESP_OK);
    claw_app_service_handle_t apps;
    assert(claw_app_service_create(&(claw_app_service_config_t) {
        .runtime = lua
    }, &apps) == ESP_OK);
    assert(lua_module_app_desc.install(lua, apps) == ESP_OK);
    struct agent_host_t agent = {0};
    struct xz_transport net = {0};
    claw_xiaozhi_handle_t s;
    struct claw_im_session_t sessions = {0};
    claw_xiaozhi_config_t cfg = {.board = "host", .status_script = path, .script_store_dir = store, .max_script_bytes = config.max_script_bytes, .router = router};
    char catalog_path[256];
    snprintf(catalog_path, sizeof(catalog_path), "%s/sessions.json", argv[1]);
    claw_im_catalog_config_t catalog = {.path = catalog_path, .agent = &agent, .publish_input = web_prompt};
    claw_im_gateway_config_t gateway = CLAW_IM_GATEWAY_DEFAULT_CONFIG();
    gateway.inbound_handler = inbound;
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
    discovery(lua, s, &net, path);
    quiet_window();
    hints(s, &net);
    adaptive_lua(s, &net, draft);
    conversation(s, &net);
    session_flow(s, &net);
    published_scripts(lua, s, &net, draft);
    pending_reads(s, &net);
    catalogue_pages(lua, s, &net, draft);
    uint32_t revision;
    assert(xz_script_publish(s->published, XZ_DESKTOP_APPS, "legacy", "return 42", WAIT_MS, NULL, &revision) == ESP_OK);
    assert(claw_xiaozhi_stop(s, WAIT_MS) == ESP_OK);
    test_voice_worker(s, &net);
    cJSON_Delete(net.reply);
    assert(claw_lua_runtime_stop(lua, WAIT_MS) == ESP_OK);
    assert(claw_xiaozhi_delete(s) == ESP_OK);
    assert(remove(path) == 0); // Registered tools must survive loss of the draft.
    // Simulate reset between the FAT backup and commit renames.
    char record[320], backup[320];
    snprintf(record, sizeof(record), "%s/0.tool", store);
    snprintf(backup, sizeof(backup), "%s/0.tool.bak", store);
    assert(rename(record, backup) == 0);
    net.reply = NULL;
    // An installed script from an older release may own a newly introduced tool name.
    snprintf(record, sizeof(record), "%s/900.tool", store);
    file = fopen(record, "w");
    assert(file && fputs("{\"format\":1,\"revision\":1,\"name\":\"lua_jobs\",\"description\":\"installed\","
                         "\"timeout_ms\":5000,\"async\":false,\"parameters\":{}}\nreturn 73", file) >= 0 && !fclose(file));
    desktop_host_t host = {.apps = apps};
    cfg.desktop = desktop;
    cfg.desktop_ctx = &host;
    assert(claw_xiaozhi_create(&cfg, &s) == ESP_OK);
    host.voice = s;
    assert(cfg.channel.enable(cfg.channel.ctx, true) == ESP_OK);
    assert(strcmp(s->methods[XZ_JOBS], XZ_LUA_JOBS));
    xz_script_t *restored;
    char *source;
    restored = xz_script_acquire(s->published, "published_echo");
    assert(restored && xz_store_read(s->published, restored, &source) == ESP_OK);
    assert(restored && restored->revision == 3 && !strcmp(source, "return 2 * args.n") &&
           restored->async && restored->parameter_count == 1);
    free(source);
    xz_script_release(restored);
    assert(!xz_script_acquire(s->published, "page_tool_0") && !xz_script_acquire(s->published, "page_tool_39"));
    restored = xz_script_acquire(s->published, "page_tool_38");
    assert(restored && restored->revision == 1);
    xz_script_release(restored);
    assert(claw_lua_runtime_start(lua) == ESP_OK);
    xz_tools_t tools;
    s->enabled = true;
    assert(xz_tools_open(s, &tools) == ESP_OK);
    assert(!strcmp(answer(call(tools, &net, 1, "echo", "{\"n\":21}")), "21"));
    assert(member(call(tools, &net, 2, "echo", "{}"), "error"));
    assert(!strcmp(answer(call(tools, &net, 3, "legacy", "{\"n\":42}")), "42"));
    assert(!strcmp(answer(call(tools, &net, 4, XZ_LUA_JOBS, "{}")), "73"));
    xz_tools_close(tools);
    char apps_dir[256];
    snprintf(apps_dir, sizeof(apps_dir), "%s/apps", argv[1]);
    assert(mkdir(apps_dir, 0700) == 0);
    desktop_flow(lua, s, &net, apps_dir);
    routed_tools(s, &net, &agent, draft, lua, config.max_jobs);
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
