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
#include "claw_task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#define XZ_AGENT_BUDGET_US (300LL * 1000000)
#define XZ_AGENT_STACK_BYTES (12 * 1024)
#define XZ_DELIVERY_TOO_LARGE "result_too_large"
#define XZ_DELIVERY_NO_MEMORY "no_memory"

// Nothing here borrows the voice worker, transport, RPC envelope or subtitle ring.
// The service mutex protects callbacks, lookup and cancellation. Only the
// job worker calls agent_host, always outside that mutex.
struct xz_task {
    claw_xiaozhi_handle_t owner;
    claw_execution_context_t ctx;
    char chat[28], correlation[48], rpc_session[XZ_SESSION_BYTES];
    cJSON *rpc_id;
    char *prompt;
    SemaphoreHandle_t wake, stopped;
    int64_t completed_us;
    uint32_t target, turn;
    agent_host_input_control_t input;
    char *routed_text;
    char output_id[sizeof(((claw_event_t *)0)->event_id)];
    bool active, ended, delivered, submitting;
    esp_err_t im_error;
    bool hint_pending;
    xz_task_result_t result;
};

const char *xz_task_phase_name(xz_task_phase_t phase)
{
    static const char *const names[] = {"running", "cancelling", "done", "failed", "timeout", "cancelled", "busy"};
    return names[phase];
}

// The legacy voice task API uses cancelling/cancelled for both Lua and Agent.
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

// IM owns the input text only until its callback returns.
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

static void fail(xz_task_t j, const char *reason)
{
    j->result.phase = XZ_TASK_FAILED;
    (void)xz_task_set_text(&j->result, reason);
}

// Only the last output of the original user turn is a voice reply. Router
// delivery and TURN_ENDED may arrive in either order, including after a switch.
static void finish_output(xz_task_t j)
{
    if (!j->ended) {
        return;
    }
    if (!j->output_id[0]) {
        fail(j, "Agent finished without a text response");
    } else if (j->im_error != ESP_OK) {
        fail(j, esp_err_to_name(j->im_error));
    } else if (j->delivered) {
        j->result.phase = XZ_TASK_DONE;
    } else {
        return;
    }
    xSemaphoreGive(j->wake);
}

static bool running_on(xz_task_t j, uint64_t id)
{
    return j && id && j->result.claw_session_id == id && j->result.phase == XZ_TASK_RUNNING;
}

esp_err_t claw_xiaozhi_route_input(claw_xiaozhi_handle_t s, const claw_execution_context_t *ctx,
                                   const char *text, const agent_host_input_control_t *control)
{
    if (!s || !ctx || !text || !*text || !control || !control->complete || ctx->request_id ||
            !ctx->channel || strcmp(ctx->channel, CLAW_IM_CHANNEL_XIAOZHI) ||
            !ctx->chat_id || strcmp(ctx->chat_id, XZ_VOICE_CHAT) || !ctx->correlation_id) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!xSemaphoreTake(s->mutex, 0)) {
        return ESP_ERR_NOT_FINISHED;
    }
    xz_task_t j = s->jobs[XZ_AGENT][0];
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (running_on(j, ctx->session_id) && !strcmp(j->correlation, ctx->correlation_id) && !j->input.complete) {
        j->routed_text = strdup(text);
        err = j->routed_text ? ESP_OK : ESP_ERR_NO_MEM;
        if (err == ESP_OK) {
            j->input = *control;
            xSemaphoreGive(j->wake);
        }
    }
    xSemaphoreGive(s->mutex);
    return err;
}

bool claw_xiaozhi_agent_event(claw_xiaozhi_handle_t s, const agent_host_event_t *e, const char *outbound_id)
{
    if (!s) {
        return false;
    }
    const claw_agent_event_t *raw = e->event;
    bool voice = e->route && !strcmp(e->route->channel, CLAW_IM_CHANNEL_XIAOZHI);
    bool closed = e->kind == AGENT_HOST_DELETED || (raw && raw->kind == CLAW_AGENT_EVENT_KIND_CLOSED);
    bool stream_failure = raw && raw->kind == CLAW_AGENT_EVENT_KIND_ERROR && !e->turn_id;
    if (!voice && !closed && !stream_failure && e->kind != AGENT_HOST_RESPONDED) {
        return false;
    }
    // Never install an IM approval binding for voice, even if the job timed out.
    bool consume = voice && raw && (raw->kind == CLAW_AGENT_EVENT_KIND_INPUT_REQUESTED ||
                                    raw->kind == CLAW_AGENT_EVENT_KIND_ERROR);
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[XZ_AGENT][0];
    if (!running_on(j, e->session_id)) {
        goto done;
    }
    if (e->kind == AGENT_HOST_RESPONDED && e->request_id == j->result.request_id) {
        j->result.request_id = 0;
    } else if (closed || stream_failure) {
        fail(j, closed ? "Agent session closed" : "Agent stream failed");
    } else if (voice && raw && j->submitting && !strcmp(j->correlation, e->route->correlation_id)) {
        if (raw->kind == CLAW_AGENT_EVENT_KIND_TURN_STARTED &&
                raw->data.turn_started.origin == CLAW_AGENT_TURN_ORIGIN_USER && !j->turn) {
            j->turn = e->turn_id;
        }
        if (!j->turn || j->turn != e->turn_id) {
            goto done;
        }
        switch (raw->kind) {
        case CLAW_AGENT_EVENT_KIND_OUTPUT_END:
            strlcpy(j->output_id, outbound_id ? outbound_id : "", sizeof(j->output_id));
            j->delivered = false;
            j->im_error = ESP_OK;
            break;
        case CLAW_AGENT_EVENT_KIND_TURN_ENDED:
            j->ended = true;
            j->result.request_id = 0;
            finish_output(j);
            break;
        case CLAW_AGENT_EVENT_KIND_ERROR:
            fail(j, raw->data.error.message ? raw->data.error.message : "Agent failed");
            break;
        case CLAW_AGENT_EVENT_KIND_INPUT_REQUESTED: {
            j->result.request_id = e->request_id;
            const char *tool = raw->data.input_requested.tool_call.name;
            strlcpy(j->result.approval_tool, tool ? tool : "", sizeof(j->result.approval_tool));
            break;
        }
        case CLAW_AGENT_EVENT_KIND_CANCELLED:
        case CLAW_AGENT_EVENT_KIND_INTERRUPTED:
            j->result.phase = XZ_TASK_CANCELLED;
            xz_task_drop_payload(&j->result);
            break;
        default:
            break;
        }
    }
    if (j->result.phase != XZ_TASK_RUNNING) {
        xSemaphoreGive(j->wake);
    }
done:
    xSemaphoreGive(s->mutex);
    return consume;
}

esp_err_t xz_im_receive(const claw_im_gateway_message_t *message, void *ctx)
{
    claw_xiaozhi_handle_t s = ctx;
    if (!message->message_id || !message->message_id[0] || strcmp(message->chat_id, XZ_VOICE_CHAT)) {
        return ESP_ERR_NOT_ALLOWED;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[XZ_AGENT][0];
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (running_on(j, message->session_id) && !strcmp(message->message_id, j->output_id) && !j->delivered) {
        err = xz_task_set_text(&j->result, message->message);
        j->delivered = true;
        j->im_error = err;
        finish_output(j);
    }
    xSemaphoreGive(s->mutex);
    return err;
}

void claw_xiaozhi_route_finished(claw_xiaozhi_handle_t s, const claw_event_t *event, esp_err_t err)
{
    if (!s) {
        return;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[XZ_AGENT][0];
    if (running_on(j, event->session_id) && !strcmp(j->correlation, event->correlation_id)) {
        if (!strcmp(event->source, CLAW_IM_CHANNEL_XIAOZHI) && !j->input.complete) {
            fail(j, err == ESP_OK ? "Router did not send the prompt to Agent" : esp_err_to_name(err));
            xSemaphoreGive(j->wake);
        } else if (j->output_id[0] && !strcmp(event->event_id, j->output_id) && !j->delivered) {
            j->im_error = err == ESP_OK ? ESP_ERR_NOT_FOUND : err;
            finish_output(j);
        }
    }
    xSemaphoreGive(s->mutex);
}

static TickType_t remaining(int64_t deadline)
{
    int64_t us = deadline - esp_timer_get_time();
    return us > 0 ? pdMS_TO_TICKS((us + 999) / 1000) : 0;
}

static esp_err_t publish_prompt(xz_task_t j)
{
    claw_xiaozhi_handle_t s = j->owner;
    claw_im_session_info_t info;
    esp_err_t err = xz_session_prepare(s, j->target, j->prompt, &info);
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    j->result.claw_session_id = info.session_id;
    strlcpy(j->result.title, info.title, sizeof(j->result.title));
    bool running = j->result.phase == XZ_TASK_RUNNING;
    xSemaphoreGive(s->mutex);
    if (!running) {
        return ESP_ERR_INVALID_STATE;
    }
    const claw_im_gateway_inbound_event_t message = {
        .source = CLAW_IM_CHANNEL_XIAOZHI, .channel = CLAW_IM_CHANNEL_XIAOZHI, .chat_id = XZ_VOICE_CHAT,
        .message_id = j->correlation, .content_type = "text", .text = j->prompt, .session_id = info.session_id
    };
    return claw_im_gateway_publish_inbound(s->gateway, &message);
}

static void agent_worker(void *arg)
{
    xz_task_t j = arg;
    claw_xiaozhi_handle_t s = j->owner;
    esp_err_t err = publish_prompt(j);
    free(j->prompt);
    j->prompt = NULL;
    if (err == ESP_OK) {
        xSemaphoreTake(j->wake, remaining(j->ctx.deadline_us));
    }
    const claw_execution_context_t route = {
        .source = CLAW_EXECUTION_SERVICE, .principal = CLAW_IM_CHANNEL_XIAOZHI,
        .channel = CLAW_IM_CHANNEL_XIAOZHI, .chat_id = XZ_VOICE_CHAT, .correlation_id = j->correlation
    };
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    // Seal admission while holding the same lock as route_input. A late action
    // cannot start a turn after cancellation or acquire an abandoned callback.
    bool accepted = false;
    j->submitting = err == ESP_OK && j->input.complete && j->result.phase == XZ_TASK_RUNNING;
    if (j->input.complete) {
        xSemaphoreGive(s->mutex);
        if (!j->submitting || (j->input.stop_requested && j->input.stop_requested(j->input.stop_ctx))) {
            err = ESP_ERR_INVALID_STATE;
        } else if (!remaining(j->ctx.deadline_us) ||
                   (j->input.deadline_us && esp_timer_get_time() >= j->input.deadline_us)) {
            err = ESP_ERR_TIMEOUT;
        } else {
            err = agent_host_session_submit_exclusive(s->agent, &route, j->result.claw_session_id, j->routed_text);
            accepted = err == ESP_OK;
        }
        free(j->routed_text);
        j->routed_text = NULL;
        j->input.complete(err, j->input.complete_ctx);
        if (accepted) {
            xSemaphoreTake(j->wake, remaining(j->ctx.deadline_us));
        }
        xSemaphoreTake(s->mutex, portMAX_DELAY);
    }
    if (j->result.phase == XZ_TASK_RUNNING) {
        if (err == ESP_ERR_NOT_FINISHED) {
            j->result.phase = XZ_TASK_BUSY;
            (void)xz_task_set_text(&j->result, "Session busy. No input submitted.");
        } else if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            fail(j, esp_err_to_name(err));
        } else {
            j->result.phase = XZ_TASK_TIMEOUT;
            (void)xz_task_set_text(&j->result, "Agent task timed out");
        }
    }
    bool cancel = accepted && !j->ended && (j->result.phase == XZ_TASK_CANCELLING || j->result.phase == XZ_TASK_TIMEOUT);
    if (cancel) {
        xSemaphoreGive(s->mutex);
        err = agent_host_session_cancel_exclusive(s->agent, &route, j->result.claw_session_id);
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            fail(j, "Unable to cancel Agent task");
        }
    }
    if (j->result.phase == XZ_TASK_CANCELLING) {
        j->result.phase = XZ_TASK_CANCELLED;
        xz_task_drop_payload(&j->result);
    }
    j->result.request_id = 0;
    j->completed_us = esp_timer_get_time();
    j->active = false;
    xSemaphoreGive(j->stopped);
    xSemaphoreGive(s->mutex);
    claw_task_delete(NULL);
}

static void dispose(xz_task_t j)
{
    if (j) {
        if (j->stopped) {
            vSemaphoreDelete(j->stopped);
        }
        if (j->wake) {
            vSemaphoreDelete(j->wake);
        }
        xz_task_drop_payload(&j->result);
        cJSON_Delete(j->rpc_id);
        free(j->prompt);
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

static esp_err_t start_agent(xz_task_t j, const char *prompt)
{
    j->prompt = strdup(prompt);
    j->wake = xSemaphoreCreateBinary();
    const claw_task_config_t task = {
        .name = "xz_agent", .stack_size = XZ_AGENT_STACK_BYTES, .priority = 4,
        .core_id = tskNO_AFFINITY, .stack_policy = CLAW_TASK_STACK_INTERNAL_ONLY
    };
    if (!j->prompt || !j->wake || claw_task_create(&task, agent_worker, j, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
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

static esp_err_t start_locked(claw_xiaozhi_handle_t s, const char *session, const cJSON *rpc,
                              const xz_lua_call_t *lua, const char *input, uint32_t target, uint32_t *id)
{
    if (s->draining || !s->enabled || atomic_load(&s->ending) || s->last_task_id == INT32_MAX) {
        return ESP_ERR_INVALID_STATE;
    }
    const xz_script_t *script = lua ? lua->script : NULL;
    xz_task_kind_t kind = !script ? XZ_AGENT : lua->background ? XZ_LUA : XZ_DIRECT;
    xz_task_t *jobs = s->jobs[kind];
    // A foreground RPC may already have moved into the background history.
    for (size_t k = kind == XZ_DIRECT ? XZ_LUA : kind; k <= kind; ++k) {
        for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[k][i]; ++i) {
            xz_task_t j = s->jobs[k][i];
            if (j->ctx.session_id == s->status.generation && !strcmp(j->rpc_session, session) && xz_same_id(j->rpc_id, rpc)) {
                if (target != j->target || (script && strcmp(j->result.script, script->name))) {
                    return ESP_ERR_INVALID_ARG;
                }
                *id = j->result.id;
                return ESP_OK;
            }
        }
    }
    if (jobs[0] && jobs[0]->active) {
        *id = jobs[0]->result.id;
        return ESP_ERR_NOT_FINISHED;
    }
    xz_task_t j = heap_caps_calloc_prefer(1, sizeof(*j), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!j) {
        return ESP_ERR_NO_MEM;
    }
    j->owner = s;
    j->target = target;
    j->result.id = s->last_task_id + 1;
    j->active = true;
    j->rpc_id = cJSON_Duplicate(rpc, true);
    strlcpy(j->rpc_session, session, sizeof(j->rpc_session));
    j->stopped = xSemaphoreCreateBinary();
    if (!j->rpc_id || !j->stopped) {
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
        const claw_router_responder_t responder = {
            .code = lua->source, .path = lua->source ? NULL : script->path, .timeout_ms = lua->timeout_ms
        };
        // The public voice job handle is available at admission, before the
        // Router selects or starts the underlying Lua job.
        snprintf(j->result.job_id, sizeof(j->result.job_id), "%016" PRIx64, (uint64_t)esp_timer_get_time());
        err = xz_request_tool(s, &j->ctx, j->result.job_id, script->name, input, &responder, script_finished, j);
        uint32_t wait_ms = script->async && !lua->background ?
                           claw_lua_foreground_wait_ms(lua->yield_time_ms, lua->timeout_ms) : 0;
        if (err == ESP_OK && wait_ms) {
            j->result.yield_at_us = esp_timer_get_time() + (int64_t)wait_ms * 1000;
        }
    } else {
        err = start_agent(j, input);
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

esp_err_t xz_task_submit(claw_xiaozhi_handle_t s, const char *session, const cJSON *rpc,
                         const xz_lua_call_t *lua, const char *input, uint32_t target, uint32_t *id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = start_locked(s, session, rpc, lua, input, target, id);
    xSemaphoreGive(s->mutex);
    return err;
}

static esp_err_t cancel_locked(xz_task_t j)
{
    if (j && j->result.phase == XZ_TASK_RUNNING) {
        if (j->result.job_id[0]) {
            esp_err_t err = claw_event_router_cancel_event(j->owner->router, j->result.job_id, &j->ctx);
            if (err != ESP_OK) {
                return err;
            }
        } else {
            xSemaphoreGive(j->wake);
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
