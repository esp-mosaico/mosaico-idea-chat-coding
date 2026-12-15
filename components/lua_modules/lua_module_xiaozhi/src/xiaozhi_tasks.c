/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#define XZ_AGENT_BUDGET_US (300LL * 1000000)
#define XZ_DELIVERY_TOO_LARGE "result_too_large"
#define XZ_DELIVERY_NO_MEMORY "no_memory"

// The voice mutex protects progress and receipt references. The transport
// owns admission, cancellation and delivery until its terminal notification.
struct xz_task {
    claw_xiaozhi_handle_t owner;
    claw_execution_context_t ctx;
    char chat[28], correlation[48], rpc_session[XZ_SESSION_BYTES];
    SemaphoreHandle_t stopped;
    int64_t completed_us;
    bool active, hint_pending;
    char *loading_args; // Owned until storage completion. A non-NULL value precedes Router admission.
    uint32_t timeout_ms;
    xz_task_result_t result;
};

const char *xz_task_phase_name(xz_task_phase_t phase)
{
    static const char *const names[] = {"running", "cancelling", "done", "failed", "timeout", "cancelled", "busy", "unknown"};
    return names[phase];
}

// The UI distinguishes cancellation from a request to stop a Lua job.
const char *xz_lua_status_name(xz_task_phase_t phase)
{
    if (phase == XZ_TASK_CANCELLING) {
        return claw_lua_job_status_name(CLAW_LUA_JOB_STOPPING);
    }
    if (phase == XZ_TASK_CANCELLED) {
        return claw_lua_job_status_name(CLAW_LUA_JOB_STOPPED);
    }
    return xz_task_phase_name(phase);
}

void xz_task_drop_payload(xz_task_result_t *result)
{
    claw_result_release(result->payload);
    result->payload = NULL;
    result->delivery_error = NULL;
}

const char *xz_task_text(const xz_task_result_t *result)
{
    if (result->delivery_error) {
        return result->delivery_error;
    }
    return result->payload ? claw_result_data(result->payload) : "";
}

// Local admission errors have no producer-owned payload.
esp_err_t xz_task_set_text(xz_task_result_t *result, const char *text)
{
    xz_task_drop_payload(result);
    if (strnlen(text, XZ_TOOL_RESULT_BYTES) == XZ_TOOL_RESULT_BYTES) {
        result->delivery_error = XZ_DELIVERY_TOO_LARGE;
        return ESP_ERR_INVALID_SIZE;
    }
    result->payload = claw_result_take(CLAW_RESULT_TEXT, strdup(text));
    if (!result->payload) {
        result->delivery_error = XZ_DELIVERY_NO_MEMORY;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static TickType_t remaining(int64_t deadline)
{
    int64_t us = deadline - esp_timer_get_time();
    return us > 0 ? pdMS_TO_TICKS((us + 999) / 1000) : 0;
}

static void agent_update(void *ctx, const claw_voice_update_t *update)
{
    xz_task_t job = ctx;
    claw_xiaozhi_handle_t s = job->owner;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_result_t *result = &job->result;
    result->claw_session_id = update->session_id;
    result->request_id = update->request_id;
    if (update->session_error) {
        result->session_error = update->session_error;
    }
    if (update->title) {
        strlcpy(result->title, update->title, sizeof(result->title));
    }
    if (update->approval_tool) {
        strlcpy(result->approval_tool, update->approval_tool, sizeof(result->approval_tool));
    }
    if (update->outcome != CLAW_VOICE_PROGRESS) {
        static const xz_task_phase_t phases[] = {
            [CLAW_VOICE_DONE] = XZ_TASK_DONE, [CLAW_VOICE_FAILED] = XZ_TASK_FAILED,
            [CLAW_VOICE_BUSY] = XZ_TASK_BUSY, [CLAW_VOICE_TIMEOUT] = XZ_TASK_TIMEOUT,
            [CLAW_VOICE_CANCELLED] = XZ_TASK_CANCELLED, [CLAW_VOICE_UNKNOWN] = XZ_TASK_UNKNOWN
        };
        result->phase = phases[update->outcome];
        result->request_id = 0;
        result->payload = claw_result_retain(update->result);
        result->delivery_error = update->delivery_error;
        if (!result->payload && !result->delivery_error && result->phase != XZ_TASK_CANCELLED) {
            result->delivery_error = XZ_DELIVERY_NO_MEMORY;
        }
        job->active = false;
        job->completed_us = esp_timer_get_time();
        xSemaphoreGive(job->stopped);
    }
    xSemaphoreGive(s->mutex);
}

static void dispose(xz_task_t j)
{
    if (j) {
        if (j->stopped) {
            vSemaphoreDelete(j->stopped);
        }
        free(j->loading_args);
        xz_task_drop_payload(&j->result);
        free(j);
    }
}

// The callback borrows a sealed payload. Keep only deliverable results, never
// private file descriptors. The voice limit cannot change the script outcome.
static void script_finished(void *arg, const char *id, const char *status, claw_result_handle_t result)
{
    (void)id;
    xz_task_t j = arg;
    claw_xiaozhi_handle_t s = j->owner;
    xz_task_phase_t phase = !strcmp(status, "done") ? XZ_TASK_DONE :
                            !strcmp(status, "timeout") ? XZ_TASK_TIMEOUT :
                            !strcmp(status, "cancelled") ? XZ_TASK_CANCELLED : XZ_TASK_FAILED;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (!result) {
        j->result.delivery_error = XZ_DELIVERY_NO_MEMORY;
    } else if (claw_result_kind(result) == CLAW_RESULT_REFERENCE || claw_result_size(result) >= XZ_TOOL_RESULT_BYTES) {
        j->result.delivery_error = XZ_DELIVERY_TOO_LARGE;
    } else {
        j->result.payload = claw_result_retain(result);
    }
    j->result.phase = phase;
    j->completed_us = esp_timer_get_time();
    j->active = false;
    xSemaphoreGive(j->stopped);
    xSemaphoreGive(s->mutex);
}

static void retain_task(xz_task_t *jobs, xz_task_t job, size_t keep)
{
    dispose(jobs[keep - 1]);
    memmove(&jobs[1], jobs, (keep - 1) * sizeof(jobs[0]));
    jobs[0] = job;
}

// The voice worker owns the pending RPC. Transfer its original job, including
// its callback context, only when the single background slot is free.
bool xz_lua_try_yield(claw_xiaozhi_handle_t s, uint32_t id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[XZ_DIRECT][0];
    xz_task_t previous = s->jobs[XZ_LUA][0];
    bool ready = j && j->result.id == id && j->active && j->result.phase == XZ_TASK_RUNNING &&
                 (!previous || !previous->active);
    if (ready) {
        s->jobs[XZ_DIRECT][0] = NULL;
        retain_task(s->jobs[XZ_LUA], j, XZ_TASK_HISTORY);
    }
    xSemaphoreGive(s->mutex);
    return ready;
}

esp_err_t xz_request_tool(claw_xiaozhi_handle_t s, const claw_execution_context_t *ctx, const char *id,
                          const char *name, const char *args, const claw_router_responder_t *responder,
                          claw_router_reply_fn callback, void *arg)
{
    claw_event_t event = {
        .source = "xiaozhi", .source_channel = "xiaozhi", .event_type = "tool",
        .content_type = "application/json", .payload_json = (char *)args
    };
    if (strlcpy(event.message_id, name, sizeof(event.message_id)) >= sizeof(event.message_id) ||
            strlcpy(event.event_id, id, sizeof(event.event_id)) >= sizeof(event.event_id)) {
        return ESP_ERR_INVALID_SIZE;
    }
    strlcpy(event.chat_id, ctx->chat_id, sizeof(event.chat_id));
    strlcpy(event.correlation_id, ctx->correlation_id, sizeof(event.correlation_id));
    return claw_event_router_request_bound(s->router, &event, ctx, responder, callback, arg);
}

static esp_err_t dispatch_script(xz_task_t j, const char *path, const char *source, const char *args)
{
    const claw_router_responder_t responder = {.code = source, .path = path, .timeout_ms = j->timeout_ms};
    return xz_request_tool(j->owner, &j->ctx, j->result.job_id, j->result.script, args, &responder, script_finished, j);
}

// The active receipt keeps the service and job alive through this callback.
// Stop and deadline checks precede dispatch, under the same lock as cancellation.
static void script_loaded(void *ctx, esp_err_t err, const char *source)
{
    xz_task_t j = ctx;
    claw_xiaozhi_handle_t s = j->owner;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    const char *failure = NULL;
    xz_task_phase_t phase = XZ_TASK_FAILED;
    if (j->result.phase == XZ_TASK_CANCELLING || s->draining) {
        phase = XZ_TASK_CANCELLED;
    } else if (esp_timer_get_time() >= j->ctx.deadline_us) {
        phase = XZ_TASK_TIMEOUT;
        failure = "Lua request timed out while loading";
    } else if (err != ESP_OK) {
        failure = "Could not load the published Lua script";
    } else {
        err = dispatch_script(j, NULL, source, j->loading_args);
        if (err == ESP_ERR_TIMEOUT) {
            phase = XZ_TASK_TIMEOUT;
        }
        if (err != ESP_OK) {
            failure = esp_err_to_name(err);
        }
    }
    free(j->loading_args);
    j->loading_args = NULL;
    if (failure || phase == XZ_TASK_CANCELLED) {
        if (failure) {
            (void)xz_task_set_text(&j->result, failure);
        }
        j->result.phase = phase;
        j->completed_us = esp_timer_get_time();
        j->active = false;
        xSemaphoreGive(j->stopped);
    }
    xSemaphoreGive(s->mutex);
}

static esp_err_t start_locked(claw_xiaozhi_handle_t s, const char *session,
                              const xz_lua_call_t *lua, const char *input, uint32_t target, uint32_t *id)
{
    if (s->draining || !s->enabled || atomic_load(&s->ending) || s->last_task_id == INT32_MAX) {
        return ESP_ERR_INVALID_STATE;
    }
    xz_script_t *script = lua ? lua->script : NULL;
    xz_task_kind_t kind = !script ? XZ_AGENT : lua->background ? XZ_LUA : XZ_DIRECT;
    xz_task_t *jobs = s->jobs[kind];
    if (jobs[0] && jobs[0]->active) {
        *id = jobs[0]->result.id;
        return ESP_ERR_NOT_FINISHED;
    }
    xz_task_t j = heap_caps_calloc_prefer(1, sizeof(*j), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!j) {
        return ESP_ERR_NO_MEM;
    }
    j->owner = s;
    j->result.id = s->last_task_id + 1;
    j->active = true;
    strlcpy(j->rpc_session, session, sizeof(j->rpc_session));
    j->stopped = xSemaphoreCreateBinary();
    if (!j->stopped) {
        dispose(j);
        return ESP_ERR_NO_MEM;
    }
    snprintf(j->chat, sizeof(j->chat), "voice-%" PRIu32, s->status.generation);
    snprintf(j->correlation, sizeof(j->correlation), "%s-%s-%" PRIu32, j->chat, script ? "lua" : "agent", j->result.id);
    j->ctx = (claw_execution_context_t) {
        .source = CLAW_EXECUTION_MCP, .session_id = s->status.generation,
        .principal = "xiaozhi", .channel = "xiaozhi", .chat_id = j->chat,
        .correlation_id = j->correlation, .tool_call_id = j->correlation,
        .deadline_us = esp_timer_get_time() + (lua ? (int64_t)lua->timeout_ms * 1000 : XZ_AGENT_BUDGET_US)
    };
    esp_err_t err;
    if (script) {
        strlcpy(j->result.script, script->name, sizeof(j->result.script));
        j->timeout_ms = lua->timeout_ms;
        // The public voice job handle is available at admission, before the
        // Router selects or starts the underlying Lua job.
        snprintf(j->result.job_id, sizeof(j->result.job_id), "%016" PRIx64, (uint64_t)esp_timer_get_time());
        if (script->revision) {
            j->loading_args = strdup(input);
            err = j->loading_args ? xz_script_read_async(s->published, script, script_loaded, j) : ESP_ERR_NO_MEM;
        } else {
            err = dispatch_script(j, script->path, NULL, input);
        }
        uint32_t wait_ms = script->async && !lua->background ?
                           claw_lua_foreground_wait_ms(lua->yield_time_ms, lua->timeout_ms) : 0;
        if (err == ESP_OK && wait_ms) {
            j->result.yield_at_us = esp_timer_get_time() + (int64_t)wait_ms * 1000;
        }
    } else {
        const claw_voice_prompt_t prompt = {
            .id = j->result.id, .target = target, .text = input, .correlation = j->correlation,
            .deadline_us = j->ctx.deadline_us, .max_text_bytes = XZ_TOOL_RESULT_BYTES - 1,
            .notify = agent_update, .ctx = j
        };
        err = s->channel.publish(s->channel.ctx, &prompt);
    }
    if (err != ESP_OK) {
        dispose(j);
        return err;
    }
    retain_task(jobs, j, kind == XZ_DIRECT ? 1 : XZ_TASK_HISTORY);
    *id = s->last_task_id = j->result.id;
    if (script) {
        ++s->status.lua_calls;
    } else {
        ++s->status.agent_calls;
    }
    return ESP_OK;
}

esp_err_t xz_task_submit(claw_xiaozhi_handle_t s, const char *session,
                         const xz_lua_call_t *lua, const char *input, uint32_t target, uint32_t *id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = start_locked(s, session, lua, input, target, id);
    xSemaphoreGive(s->mutex);
    return err;
}

static esp_err_t cancel_locked(xz_task_t j)
{
    if (j && j->result.phase == XZ_TASK_RUNNING) {
        if (j->loading_args) {
            j->result.phase = XZ_TASK_CANCELLING;
            return ESP_OK;
        }
        if (j->result.job_id[0]) {
            esp_err_t err = claw_event_router_cancel_event(j->owner->router, j->result.job_id, &j->ctx);
            if (err != ESP_OK) {
                return err;
            }
        } else {
            j->owner->channel.cancel(j->owner->channel.ctx, j->result.id);
        }
        j->result.phase = XZ_TASK_CANCELLING;
    }
    return ESP_OK;
}

void xz_tasks_cancel_locked(claw_xiaozhi_handle_t s)
{
    for (size_t k = 0; k < XZ_TASK_KINDS; ++k) {
        esp_err_t err = cancel_locked(s->jobs[k][0]);
        if (err != ESP_OK) {
            ESP_LOGW("xiaozhi", "Task cancellation failed: %s", esp_err_to_name(err));
        }
    }
}

static void snapshot(const xz_task_result_t *r, xz_task_result_t *out)
{
    xz_task_drop_payload(out);
    *out = *r;
    if (r->phase != XZ_TASK_RUNNING) {
        out->request_id = 0;
    }
    // Never publish intermediate Agent output or borrow storage after unlock.
    if (r->phase >= XZ_TASK_DONE) {
        out->payload = claw_result_retain(r->payload);
    } else {
        out->payload = NULL;
        out->delivery_error = NULL;
    }
}

esp_err_t xz_task_get(claw_xiaozhi_handle_t s, xz_task_kind_t kind, uint32_t id, bool cancel, xz_task_result_t *out)
{
    if (cancel && !id) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NOT_FOUND;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[kind][i]; ++i) {
        xz_task_t j = s->jobs[kind][i];
        if (!id || id == j->result.id) {
            err = cancel ? cancel_locked(j) : ESP_OK;
            snapshot(&j->result, out);
            break;
        }
    }
    xSemaphoreGive(s->mutex);
    return err;
}

// Only expose retained voice jobs. A runtime ID alone never grants access
// to an Agent job, a child VM or an unrelated service.
static xz_task_t lua_find_locked(claw_xiaozhi_handle_t s, const char *id)
{
    for (size_t k = XZ_LUA; k < XZ_TASK_KINDS; ++k) {
        for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[k][i]; ++i) {
            xz_task_t j = s->jobs[k][i];
            if (!strcmp(id, j->result.job_id)) {
                return j;
            }
        }
    }
    return NULL;
}

esp_err_t xz_lua_select(claw_xiaozhi_handle_t s, const char *id, bool cancel, xz_task_result_t *out)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = lua_find_locked(s, id);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (j) {
        err = cancel ? cancel_locked(j) : ESP_OK;
        snapshot(&j->result, out);
    }
    xSemaphoreGive(s->mutex);
    return err;
}

esp_err_t xz_lua_tail(claw_xiaozhi_handle_t s, const char *id, uint64_t since, uint32_t max_bytes, char **out)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = lua_find_locked(s, id);
    esp_err_t err = j ? claw_event_router_reply_tail(s->router, id, &j->ctx, since, max_bytes, out) : ESP_ERR_NOT_FOUND;
    xSemaphoreGive(s->mutex);
    return err;
}

esp_err_t xz_lua_list(claw_xiaozhi_handle_t s, cJSON *list)
{
    bool ok = true;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t k = XZ_LUA; ok && k < XZ_TASK_KINDS; ++k) {
        for (size_t i = 0; ok && i < XZ_TASK_HISTORY && s->jobs[k][i]; ++i) {
            const xz_task_result_t *r = &s->jobs[k][i]->result;
            cJSON *row = cJSON_CreateObject();
            if (!cJSON_AddItemToArray(list, row)) {
                cJSON_Delete(row);
                ok = false;
                break;
            }
            ok = cJSON_AddStringToObject(row, "job_id", r->job_id) && cJSON_AddNumberToObject(row, "task_id", r->id) &&
                 cJSON_AddStringToObject(row, "script", r->script) && cJSON_AddStringToObject(row, "status", xz_lua_status_name(r->phase));
        }
    }
    xSemaphoreGive(s->mutex);
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
}

void xz_task_detach(claw_xiaozhi_handle_t s, xz_task_kind_t kind, uint32_t id, bool receipted)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[kind][0];
    if (j && j->result.id == id && !j->result.detached) {
        j->result.detached = true;
        j->hint_pending = receipted;
    }
    xSemaphoreGive(s->mutex);
}

void xz_task_dismiss_hint(claw_xiaozhi_handle_t s, xz_task_kind_t kind, uint32_t id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[kind][i]; ++i) {
        xz_task_t j = s->jobs[kind][i];
        if (j->result.id == id) {
            j->hint_pending = false;
            break;
        }
    }
    xSemaphoreGive(s->mutex);
}

// Claim once before publishing. Even a failed send may have reached the peer.
uint32_t xz_task_take_hint(claw_xiaozhi_handle_t s, xz_task_kind_t kind, const char *session)
{
    uint32_t id = 0;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    // Only the newest Agent request can speak. Queue retained Lua completions in order.
    size_t count = kind == XZ_AGENT ? 1 : XZ_TASK_HISTORY;
    while (count) {
        xz_task_t j = s->jobs[kind][--count];
        if (j && j->hint_pending && !j->active && s->running && !atomic_load(&s->ending) &&
                j->ctx.session_id == s->status.generation && *session && !strcmp(session, j->rpc_session)) {
            j->hint_pending = false;
            if (esp_timer_get_time() - j->completed_us < XZ_TASK_HINT_MS * 1000LL &&
                    (j->result.phase == XZ_TASK_DONE || j->result.phase == XZ_TASK_FAILED || j->result.phase == XZ_TASK_TIMEOUT)) {
                id = j->result.id;
                break;
            }
        }
    }
    xSemaphoreGive(s->mutex);
    return id;
}

const xz_task_result_t *xz_task_background_locked(claw_xiaozhi_handle_t s)
{
    const xz_task_result_t *latest = NULL;
    for (size_t k = 0; k < XZ_TASK_KINDS; ++k) {
        for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[k][i]; ++i) {
            xz_task_t j = s->jobs[k][i];
            if (j->result.detached) {
                if (!latest || j->result.id > latest->id) {
                    latest = &j->result;
                }
                break;
            }
        }
    }
    return latest;
}

bool xz_task_view_locked(claw_xiaozhi_handle_t s, xz_task_result_t *view)
{
    const xz_task_result_t *r = xz_task_background_locked(s);
    if (r) {
        if (r->id == view->id && r->phase == view->phase && r->request_id == view->request_id) {
            return false;
        }
        snapshot(r, view);
        return true;
    }
    if (view->id) {
        xz_task_drop_payload(view);
        view->id = 0;
        return true;
    }
    return false;
}

esp_err_t xz_tasks_stop(claw_xiaozhi_handle_t s, int64_t deadline)
{
    // Admission and the voice worker have already drained. On timeout the
    // service stays alive and owns all jobs until the next stop attempt.
    for (size_t k = 0; k < XZ_TASK_KINDS; ++k) {
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        xz_task_t j = s->jobs[k][0];
        bool active = j && j->active;
        esp_err_t err = cancel_locked(j);
        xSemaphoreGive(s->mutex);
        if (err != ESP_OK) {
            return err;
        }
        if (active && !xSemaphoreTake(j->stopped, remaining(deadline))) {
            return ESP_ERR_TIMEOUT;
        }
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t k = 0; k < XZ_TASK_KINDS; ++k) {
        for (size_t i = 0; i < XZ_TASK_HISTORY; ++i) {
            dispose(s->jobs[k][i]);
            s->jobs[k][i] = NULL;
        }
    }
    xSemaphoreGive(s->mutex);
    return ESP_OK;
}
