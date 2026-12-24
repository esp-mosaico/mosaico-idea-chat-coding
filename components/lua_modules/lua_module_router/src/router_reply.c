/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "router_internal.h"
#include "lua_module_router.h"
#include "claw_lua_wait.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include <stdlib.h>
#include <string.h>

#define REPLY_TTL_US (CONFIG_CLAW_ROUTER_REPLY_TTL_S * 1000000LL)
#define REPLY_STORAGE_BYTES CONFIG_CLAW_ROUTER_REPLY_BYTES
#define REPLY_ERROR(code) "{\"code\":\"" code "\"}"

// The list and byte accounting are protected by the Router mutex. An active
// request is pinned through its one-shot callback. No reply is stored in last
// or in the publicly readable routing receipts.
struct router_reply_t {
    router_reply_t *next;
    char id[sizeof(((claw_event_t *)0)->event_id)];
    claw_execution_source_t source;
    uint64_t session, agent;
    char principal[128];
    claw_router_reply_fn callback;
    void *ctx;
    const char *status, *error; // Static names and Router-generated errors only.
    claw_result_handle_t result;
    size_t bytes;
    int64_t expires; // Zero while pinned.
    bool terminal, pollable, consumed;
    claw_lua_wait_node_t *waiters;
    size_t readers;
    claw_lua_job_id_t job;
    router_execution_t *command; // Non-NULL only while waiting for the owner's poll.
};

static void drop_payload_locked(claw_event_router_handle_t h, router_reply_t *r)
{
    h->reply_bytes -= r->bytes;
    r->bytes = 0;
    claw_result_release(r->result);
    r->result = NULL;
}

static void remove_reply(claw_event_router_handle_t h, router_reply_t **link)
{
    router_reply_t *r = *link;
    *link = r->next;
    h->reply_count--;
    drop_payload_locked(h, r);
    free(r);
}

// A poll can win the race with the result worker. Keep the record pinned only
// until the worker and any already registered waiters have dropped their loans.
static void retire_consumed_locked(claw_event_router_handle_t h, router_reply_t *r)
{
    if (r->consumed && r->expires && !r->readers) {
        for (router_reply_t **p = &h->replies; *p; p = &(*p)->next) {
            if (*p == r) {
                remove_reply(h, p);
                return;
            }
        }
    }
}

void router_replies_free(claw_event_router_handle_t h)
{
    while (h->replies) {
        remove_reply(h, &h->replies);
    }
}

static bool evict_oldest(claw_event_router_handle_t h)
{
    router_reply_t **oldest = NULL;
    for (router_reply_t **p = &h->replies; *p; p = &(*p)->next) {
        if (!(*p)->readers && (*p)->expires && (!oldest || (*p)->expires < (*oldest)->expires)) {
            oldest = p;
        }
    }
    if (oldest) {
        remove_reply(h, oldest);
    }
    return oldest != NULL;
}

static router_reply_t *find_reply(claw_event_router_handle_t h, const char *id)
{
    int64_t now = esp_timer_get_time();
    router_reply_t **p = &h->replies;
    while (*p) {
        if (!(*p)->readers && (*p)->expires && (*p)->expires <= now) {
            remove_reply(h, p);
        } else if (!strcmp((*p)->id, id)) {
            return *p;
        } else {
            p = &(*p)->next;
        }
    }
    return NULL;
}

esp_err_t router_reply_reserve_locked(claw_event_router_handle_t h, router_event_t *packet,
                                      const router_request_t *request)
{
    if (find_reply(h, packet->event.event_id)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!request) {
        return ESP_OK;
    }
    if (h->reply_count >= CONFIG_CLAW_ROUTER_REPLY_COUNT && !evict_oldest(h)) {
        return CLAW_LUA_ERR_BUSY;
    }
    router_reply_t *r = heap_caps_calloc_prefer(1, sizeof(*r), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!r) {
        return ESP_ERR_NO_MEM;
    }
    strcpy(r->id, packet->event.event_id);
    strcpy(r->principal, packet->context.principal);
    r->source = packet->context.source;
    r->session = packet->context.session_id;
    r->agent = packet->context.agent_id;
    r->pollable = request->responder && (request->responder->command || request->responder->native);
    r->callback = request->callback;
    r->ctx = request->ctx;
    packet->reply = r;
    r->next = h->replies;
    h->replies = r;
    h->reply_count++;
    return ESP_OK;
}

// Inspect the same immutable snapshot as execution. Ambiguous requests must
// fail before any side effects. Plain publications skip this check entirely.
bool router_reply_validate(router_execution_t *e)
{
    bool matched = false, found = false;
    const cJSON *rule, *action;
    const char *remainder;
    router_reply_t *r = e->packet->reply;
    cJSON_ArrayForEach(rule, e->rules->root) {
        if (!router_rule_matches(rule, &e->packet->event, &remainder)) {
            continue;
        }
        matched = true;
        cJSON_ArrayForEach(action, cJSON_GetObjectItemCaseSensitive(rule, "actions")) {
            if (!strcmp(router_string(action, "type"), "drop")) {
                goto end;
            }
            if (router_bool(action, "reply", false)) {
                if (found) {
                    r->error = REPLY_ERROR("duplicate_reply");
                    e->result.last_error = ESP_ERR_INVALID_STATE;
                    return false;
                }
                found = true;
            }
        }
        if (router_bool(rule, "consume_on_match", false)) {
            break;
        }
    }
end:
    if (!found && !rule && e->packet->responder.timeout_ms) {
        e->use_default = true;
        return true;
    }
    if (!found) {
        r->error = matched ? REPLY_ERROR("no_reply") : REPLY_ERROR("no_match");
        e->result.last_error = ESP_ERR_NOT_FOUND;
    }
    return found;
}

static void store_locked(claw_event_router_handle_t h, router_reply_t *r, const char *status,
                         claw_result_handle_t result)
{
    size_t bytes = result ? claw_result_size(result) + 1 : 0;
    while (bytes <= REPLY_STORAGE_BYTES && bytes > REPLY_STORAGE_BYTES - h->reply_bytes && evict_oldest(h)) {
    }
    if (!result || bytes > REPLY_STORAGE_BYTES - h->reply_bytes) {
        claw_result_release(result);
        r->error = REPLY_ERROR("result_delivery_failed");
        return;
    }
    r->bytes = bytes;
    h->reply_bytes += bytes;
    r->result = result;
    r->status = status;
}

void router_reply_started(router_execution_t *e)
{
    router_lock(e->owner);
    strcpy(e->packet->reply->job, e->job);
    router_unlock(e->owner);
}

void router_reply_capture(router_execution_t *e, const char *id, claw_lua_job_status_t status)
{
    claw_result_handle_t result = NULL;
    claw_event_router_handle_t h = e->owner;
    esp_err_t err = claw_lua_runtime_acquire_result(h->config.runtime, id, &e->native_context, &result);
    router_lock(h);
    store_locked(h, e->packet->reply, status == CLAW_LUA_JOB_STOPPED ? "cancelled" : claw_lua_job_status_name(status),
                 err == ESP_OK ? result : NULL);
    router_unlock(h);
}

static void fail_reply(claw_event_router_handle_t h, router_reply_t *r, const char *status, const char *error)
{
    // Cancellation can supersede a captured script value before routing ends.
    drop_payload_locked(h, r);
    r->status = status;
    r->error = error;
    // Lua can render static errors directly. Native callback and poll consumers
    // share a single handle. Never evict another reply to allocate an error.
    size_t bytes = strlen(error) + 1;
    if ((r->callback || r->pollable) && bytes <= REPLY_STORAGE_BYTES - h->reply_bytes) {
        r->result = claw_result_take(CLAW_RESULT_ERROR, strdup(error));
        if (r->result) {
            r->bytes = bytes;
            h->reply_bytes += bytes;
            r->error = NULL;
        }
    }
}

void router_reply_finish_locked(claw_event_router_handle_t h, router_event_t *packet)
{
    router_reply_t *r = packet->reply;
    if (!r) {
        return;
    }
    if (packet->cancelled || h->stopping) {
        fail_reply(h, r, "cancelled", REPLY_ERROR("cancelled"));
    } else if (packet->result.last_error == ESP_ERR_TIMEOUT && (!r->status || !strcmp(r->status, "cancelled"))) {
        fail_reply(h, r, "timeout", REPLY_ERROR("timeout"));
    } else if (!r->status) {
        const char *error = packet->result.last_error == CLAW_LUA_ERR_BUSY ? REPLY_ERROR("busy") :
                            packet->result.last_error == ESP_ERR_NO_MEM ? REPLY_ERROR("no_memory") :
                            REPLY_ERROR("action_failed");
        fail_reply(h, r, "failed", r->error ? r->error : error);
    }
    // A later auxiliary action can fail without invalidating an actual
    // business result. Its error stays available in router.result(id).
    r->terminal = true;
    for (claw_lua_wait_node_t *node = r->waiters; node; node = node->next) {
        claw_lua_waker_wake(node->waker);
    }
}

void router_reply_notify(claw_event_router_handle_t h, router_event_t *packet)
{
    router_reply_t *r = packet->reply;
    if (!r) {
        return;
    }
    if (r->callback) {
        r->callback(r->ctx, r->id, r->status, r->result);
    }
    router_lock(h);
    r->callback = NULL;
    r->ctx = NULL;
    r->expires = esp_timer_get_time() + REPLY_TTL_US;
    packet->reply = NULL;
    retire_consumed_locked(h, r);
    router_unlock(h);
}

static router_reply_t *owned_reply(claw_event_router_handle_t h, const char *id, const claw_execution_context_t *ctx)
{
    router_reply_t *r = find_reply(h, id);
    return r && ctx->source == r->source && ctx->session_id == r->session && ctx->agent_id == r->agent &&
           !strcmp(ctx->principal, r->principal) ? r : NULL;
}

typedef struct {
    claw_event_router_handle_t owner;
    router_reply_t *reply;
} reply_wait_t;

static bool ready(void *ctx)
{
    reply_wait_t *wait = ctx;
    router_lock(wait->owner);
    bool done = wait->reply->terminal;
    router_unlock(wait->owner);
    return done;
}

static void bind_waiter(void *ctx, claw_lua_wait_node_t *node)
{
    reply_wait_t *wait = ctx;
    router_lock(wait->owner);
    node->next = wait->reply->waiters;
    wait->reply->waiters = node;
    router_unlock(wait->owner);
}

static void unbind_waiter(void *ctx, claw_lua_wait_node_t *node)
{
    reply_wait_t *wait = ctx;
    router_lock(wait->owner);
    for (claw_lua_wait_node_t **p = &wait->reply->waiters; *p; p = &(*p)->next) {
        if (*p == node) {
            *p = node->next;
            break;
        }
    }
    router_unlock(wait->owner);
}

esp_err_t lua_module_router_wait_reply(claw_event_router_handle_t h, lua_State *L, const char *id,
                                       uint32_t wait_ms, char **json)
{
    const claw_execution_context_t *ctx = L ? claw_lua_runtime_context(L) : NULL;
    if (!h || !id || !ctx || !ctx->principal || !json) {
        return ESP_ERR_INVALID_ARG;
    }
    *json = NULL;
    router_lock(h);
    router_reply_t *r = owned_reply(h, id, ctx);
    if (r) {
        r->readers++;
    }
    router_unlock(h);
    if (!r) {
        return ESP_ERR_NOT_FOUND;
    }
    static const claw_lua_wait_ops_t ops = {.ready = ready, .bind = bind_waiter, .unbind = unbind_waiter};
    reply_wait_t wait = {.owner = h, .reply = r};
    const claw_lua_wait_source_t source = {.ops = &ops, .ctx = &wait};
    claw_lua_wait_result_t result = claw_lua_wait_one_try(L, &source, wait_ms ? wait_ms : CLAW_LUA_WAIT_INFINITE);
    esp_err_t err;
    if (result == CLAW_LUA_WAIT_STOPPED) {
        (void)claw_event_router_cancel_event(h, id, ctx);
        err = ESP_ERR_INVALID_STATE;
    } else {
        err = claw_event_router_reply_result(h, id, ctx, json);
    }
    router_lock(h);
    r->readers--;
    retire_consumed_locked(h, r);
    router_unlock(h);
    return err;
}

esp_err_t claw_event_router_reply_result(claw_event_router_handle_t h, const char *id,
                                         const claw_execution_context_t *ctx, char **json)
{
    if (!h || !id || !*id || !ctx || !ctx->principal || !json) {
        return ESP_ERR_INVALID_ARG;
    }
    *json = NULL;
    router_lock(h);
    router_reply_t *r = owned_reply(h, id, ctx);
    if (!r) {
        router_unlock(h);
        return ESP_ERR_NOT_FOUND;
    }
    if (!r->terminal) {
        router_unlock(h);
        return ESP_ERR_NOT_FINISHED;
    }
    // Status and local errors are static. The result reference is independent
    // of reply history while the caller serializes the envelope outside the lock.
    const char *status = r->status, *error = r->error;
    claw_result_handle_t result = claw_result_retain(r->result);
    router_unlock(h);
    cJSON *obj = cJSON_CreateObject();
    if (obj && cJSON_AddStringToObject(obj, "event_id", id) &&
            cJSON_AddStringToObject(obj, "status", status) &&
            cJSON_AddRawToObject(obj, error ? "error" : claw_result_field(result),
                                 error ? error : claw_result_data(result))) {
        *json = cJSON_PrintUnformatted(obj);
    }
    cJSON_Delete(obj);
    claw_result_release(result);
    return *json ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t claw_event_router_reply_tail(claw_event_router_handle_t h, const char *id,
                                       const claw_execution_context_t *ctx, uint64_t since, uint32_t max_bytes,
                                       char **json)
{
    if (!h || !id || !ctx || !ctx->principal || !json) {
        return ESP_ERR_INVALID_ARG;
    }
    *json = NULL;
    claw_lua_job_id_t job = {0};
    router_lock(h);
    router_reply_t *r = owned_reply(h, id, ctx);
    if (r) {
        strcpy(job, r->job);
    }
    router_unlock(h);
    if (!job[0]) {
        return ESP_ERR_NOT_FOUND;
    }
    char *logs = NULL;
    esp_err_t err = claw_lua_runtime_tail(h->config.runtime, CLAW_LUA_JOB_BY_ID, job, ctx, since, max_bytes, &logs);
    if (err != ESP_OK) {
        return err;
    }
    // Keep the externally visible handle stable across get, tail and stop.
    cJSON *body = cJSON_Parse(logs);
    claw_lua_runtime_buffer_free(logs);
    if (body && cJSON_SetValuestring(cJSON_GetObjectItemCaseSensitive(body, "job_id"), id)) {
        *json = cJSON_PrintUnformatted(body);
    }
    cJSON_Delete(body);
    return *json ? ESP_OK : ESP_ERR_NO_MEM;
}

void router_command_begin(router_execution_t *e)
{
    router_lock(e->owner);
    e->native_context = e->packet->context;
    e->native_action = true;
    e->waiting = true;
    e->completed = false;
    e->cancel_sent = false;
    e->packet->reply->command = e;
    router_unlock(e->owner);
}

bool router_command_cancel_locked(router_execution_t *e)
{
    if (!e->packet->reply || e->packet->reply->command != e) {
        return false;
    }
    e->packet->reply->command = NULL;
    return true;
}

esp_err_t claw_event_router_poll_command(claw_event_router_handle_t h, const char *id,
                                         const claw_execution_context_t *ctx, claw_router_command_fn serve,
                                         void *arg, claw_result_handle_t *result)
{
    if (!h || !id || !ctx || !ctx->principal || !result) {
        return ESP_ERR_INVALID_ARG;
    }
    *result = NULL;
    router_lock(h);
    router_reply_t *r = owned_reply(h, id, ctx);
    if (!r || !r->pollable || r->consumed) {
        router_unlock(h);
        return ESP_ERR_NOT_FOUND;
    }
    if (r->terminal) {
        *result = claw_result_retain(r->result);
        r->consumed = true;
        retire_consumed_locked(h, r);
        router_unlock(h);
        return *result ? ESP_OK : ESP_ERR_NO_MEM;
    }
    router_execution_t *e = r->command;
    if (!e || e->packet->cancelled || h->stopping || esp_timer_get_time() >= e->native_context.deadline_us) {
        router_unlock(h);
        return ESP_ERR_NOT_FINISHED;
    }
    if (!serve) {
        router_unlock(h);
        return ESP_ERR_INVALID_ARG;
    }
    // Claim once. The coordinator now drains this call even on cancellation.
    r->command = NULL;
    router_unlock(h);
    char *body = NULL;
    esp_err_t err = serve(arg, &body);
    router_reply_native_complete(e, err, claw_result_take(err == ESP_OK ? CLAW_RESULT_VALUE : CLAW_RESULT_ERROR, body));
    return ESP_ERR_NOT_FINISHED;
}

void router_reply_native_complete(void *ctx, esp_err_t err, claw_result_handle_t result)
{
    router_execution_t *e = ctx;
    claw_event_router_handle_t h = e->owner;
    router_lock(h);
    if (esp_timer_get_time() >= e->native_context.deadline_us) {
        err = ESP_ERR_TIMEOUT;
    }
    if (!result && err == ESP_OK) {
        err = ESP_ERR_NO_MEM;
    }
    // A deadline can race a completed side effect. Only its recovery receipt
    // can cross the deadline, never a late value or a cancelled request.
    claw_result_handle_t receipt = e->timeout_reply;
    e->timeout_reply = NULL;
    if (h->stopping || e->packet->cancelled) {
        claw_result_release(result);
    } else if (err == ESP_ERR_TIMEOUT) {
        claw_result_release(result);
        if (receipt && claw_result_kind(receipt) == CLAW_RESULT_ERROR) {
            store_locked(h, e->packet->reply, "timeout", receipt);
            receipt = NULL;
        }
    } else if (result) {
        store_locked(h, e->packet->reply, err == ESP_OK ? "done" : "failed", result);
    }
    claw_result_release(receipt);
    e->completion_error = err;
    e->completed = true;
    xSemaphoreGive(h->wake);
    router_unlock(h);
}
