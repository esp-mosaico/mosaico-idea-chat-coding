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

// Nothing here borrows the voice worker, transport, RPC envelope or subtitle ring.
// The service mutex protects publication, lookup, cancellation and the observer.
// The job worker and stop-time cleanup call agent_host outside that mutex.
struct xz_task {
    claw_xiaozhi_handle_t owner;
    claw_execution_context_t ctx;
    char chat[28], correlation[48], rpc_session[XZ_SESSION_BYTES];
    cJSON *rpc_id;
    char *prompt;
    SemaphoreHandle_t wake, stopped;
    claw_lua_job_id_t lua_job;
    uint32_t sid;
    bool active, observer, detached, oversized;
    bool hint_pending;
    xz_task_result_t result;
};

const char *xz_task_phase_name(xz_task_phase_t phase)
{
    static const char *const names[] = {"running", "cancelling", "done", "failed", "timeout", "cancelled"};
    return names[phase];
}

static void fail(xz_task_t j, const char *reason)
{
    j->result.phase = XZ_TASK_FAILED;
    strlcpy(j->result.text, reason, sizeof(j->result.text));
}

static bool observe(const agent_host_event_t *e, void *arg)
{
    xz_task_t j = arg;
    claw_xiaozhi_handle_t s = j->owner;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    bool mine = j->sid && e->session_id == j->sid;
    // A stream may fail before TURN_STARTED has assigned a reply route.
    bool stream_failure = e->event && !e->turn_id && (e->event->kind == CLAW_AGENT_EVENT_KIND_ERROR ||
                                                      e->event->kind == CLAW_AGENT_EVENT_KIND_CLOSED);
    if (mine && j->result.phase == XZ_TASK_RUNNING && e->event &&
            (stream_failure || (e->route && !strcmp(e->route->correlation_id, j->correlation)))) {
        switch (e->event->kind) {
        case CLAW_AGENT_EVENT_KIND_OUTPUT_END:
            // A turn may emit intermediate outputs before running tools.
            if (e->text && *e->text) {
                j->oversized = strlcpy(j->result.text, e->text, sizeof(j->result.text)) >= sizeof(j->result.text);
            }
            break;
        case CLAW_AGENT_EVENT_KIND_TURN_ENDED:
            if (j->oversized) {
                fail(j, "Local Agent response exceeds the tool result limit");
            } else if (!*j->result.text) {
                fail(j, "Local Agent finished without a text response");
            } else {
                j->result.phase = XZ_TASK_DONE;
            }
            break;
        case CLAW_AGENT_EVENT_KIND_ERROR:
            fail(j, e->event->data.error.message ? e->event->data.error.message : "Local Agent failed");
            break;
        case CLAW_AGENT_EVENT_KIND_INPUT_REQUESTED:
            fail(j, "Local Agent requires approval on the device");
            break;
        case CLAW_AGENT_EVENT_KIND_CANCELLED:
        case CLAW_AGENT_EVENT_KIND_INTERRUPTED:
            j->result.phase = XZ_TASK_CANCELLING;
            break;
        case CLAW_AGENT_EVENT_KIND_CLOSED:
            fail(j, "Local Agent session closed");
            break;
        default:
            break;
        }
        if (j->result.phase != XZ_TASK_RUNNING) {
            xSemaphoreGive(j->wake);
        }
    }
    xSemaphoreGive(s->mutex);
    return mine;
}

static TickType_t remaining(int64_t deadline)
{
    int64_t us = deadline - esp_timer_get_time();
    return us > 0 ? pdMS_TO_TICKS((us + 999) / 1000) : 0;
}

// Deleting an ephemeral session also cancels unfinished turns. Keep ownership
// on a cleanup failure so stop can retry without freeing a borrowed observer.
static esp_err_t release_session(xz_task_t j)
{
    agent_host_handle_t host = j->owner->agent;
    if (j->sid) {
        esp_err_t err = agent_host_session_delete(host, &j->ctx, j->sid);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            return err;
        }
    }
    if (j->observer) {
        esp_err_t err = agent_host_remove_observer(host, observe, j);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            return err;
        }
        j->observer = false;
    }
    j->sid = 0;
    return ESP_OK;
}

static void agent_worker(void *arg)
{
    xz_task_t j = arg;
    claw_xiaozhi_handle_t s = j->owner;
    esp_err_t err = agent_host_session_create(s->agent, &j->ctx, CLAW_AGENT_SESSION_PERSISTENCE_EPHEMERAL, &j->sid);
    if (err == ESP_OK) {
        err = agent_host_add_observer(s->agent, observe, j);
        j->observer = err == ESP_OK;
    }
    if (err == ESP_OK) {
        err = agent_host_session_open(s->agent, &j->ctx, j->sid);
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    bool submit = j->result.phase == XZ_TASK_RUNNING && !s->draining;
    xSemaphoreGive(s->mutex);
    if (err == ESP_OK && submit) {
        err = agent_host_session_submit(s->agent, &j->ctx, j->sid, j->prompt);
    }
    free(j->prompt);
    j->prompt = NULL;
    if (err == ESP_OK && submit) {
        xSemaphoreTake(j->wake, remaining(j->ctx.deadline_us));
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (j->result.phase == XZ_TASK_RUNNING) {
        if (err != ESP_OK) {
            fail(j, esp_err_to_name(err));
        } else if (!submit) {
            j->result.phase = XZ_TASK_CANCELLING;
        } else {
            j->result.phase = XZ_TASK_TIMEOUT;
            strlcpy(j->result.text, "Agent task timed out", sizeof(j->result.text));
        }
    }
    xSemaphoreGive(s->mutex);
    err = release_session(j);
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (err != ESP_OK) {
        ESP_LOGW("xiaozhi", "Agent session cleanup failed: %s", esp_err_to_name(err));
    }
    if (j->result.phase == XZ_TASK_CANCELLING) {
        if (err == ESP_OK) {
            j->result.phase = XZ_TASK_CANCELLED;
            j->result.text[0] = 0;
        } else {
            fail(j, "Unable to cancel Agent task");
        }
    }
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
        cJSON_Delete(j->rpc_id);
        free(j->prompt);
        free(j);
    }
}

xz_task_phase_t xz_lua_result(const claw_lua_job_snapshot_t *snap, esp_err_t err, char text[XZ_TOOL_RESULT_BYTES])
{
    if (err != ESP_OK) {
        strlcpy(text, esp_err_to_name(err), XZ_TOOL_RESULT_BYTES);
        return XZ_TASK_FAILED;
    }
    xz_task_phase_t phase = snap->status == CLAW_LUA_JOB_DONE ? XZ_TASK_DONE :
                            snap->status == CLAW_LUA_JOB_TIMEOUT ? XZ_TASK_TIMEOUT :
                            snap->status == CLAW_LUA_JOB_STOPPED ? XZ_TASK_CANCELLED : XZ_TASK_FAILED;
    // An oversized runtime envelope cannot produce an inline voice reply.
    cJSON *json = snap->length <= XZ_WIRE_LIMIT ? cJSON_Parse(snap->json) : NULL;
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(json, phase == XZ_TASK_DONE ? "value" : "error");
    char *output = value ? cJSON_PrintUnformatted(value) : NULL;
    if (!output || strlen(output) >= XZ_TOOL_RESULT_BYTES) {
        strlcpy(text, "Script returned no inline result or exceeded the device tool limit", XZ_TOOL_RESULT_BYTES);
        if (phase == XZ_TASK_DONE) {
            phase = XZ_TASK_FAILED;
        }
    } else {
        strlcpy(text, output, XZ_TOOL_RESULT_BYTES);
    }
    cJSON_free(output);
    cJSON_Delete(json);
    return phase;
}

// The runtime pins the record through this callback. Readers only access text
// after terminal publication, and stop must drain the callback before disposal.
static void lua_finished(const char *id, claw_lua_job_status_t status, void *arg)
{
    (void)status;
    xz_task_t j = arg;
    claw_xiaozhi_handle_t s = j->owner;
    claw_lua_job_snapshot_t snap = {0};
    esp_err_t err = claw_lua_runtime_get(s->lua, id, &j->ctx, &snap);
    xz_task_phase_t phase = xz_lua_result(&snap, err, j->result.text);
    claw_lua_runtime_snapshot_free(&snap);
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    j->result.phase = phase;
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

static esp_err_t start_locked(claw_xiaozhi_handle_t s, const char *session, const cJSON *rpc,
                              const xz_script_t *script, const char *input, uint32_t *id)
{
    if (s->draining || !s->enabled || atomic_load(&s->ending) || s->last_task_id == INT32_MAX) {
        return ESP_ERR_INVALID_STATE;
    }
    xz_task_t *jobs = s->jobs[script ? XZ_LUA : XZ_AGENT];
    for (size_t i = 0; i < XZ_TASK_HISTORY && jobs[i]; ++i) {
        xz_task_t j = jobs[i];
        if (j->ctx.session_id == s->status.generation && !strcmp(j->rpc_session, session) && xz_same_id(j->rpc_id, rpc)) {
            *id = j->result.id;
            return ESP_OK;
        }
    }
    if (jobs[0] && (jobs[0]->active || jobs[0]->sid)) {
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
        .deadline_us = esp_timer_get_time() + (script ? (int64_t)script->timeout_ms * 1000 : XZ_AGENT_BUDGET_US)
    };
    esp_err_t err;
    if (script) {
        j->detached = true;
        strlcpy(j->result.script, script->name, sizeof(j->result.script));
        const claw_lua_request_t request = {
            .path = script->path, .args_json = input, .timeout_set = true, .timeout_ms = script->timeout_ms,
            .on_complete = lua_finished, .completion_ctx = j
        };
        err = claw_lua_runtime_submit(s->lua, &request, &j->ctx, j->lua_job);
    } else {
        err = start_agent(j, input);
    }
    if (err != ESP_OK) {
        dispose(j);
        return err;
    }
    dispose(jobs[XZ_TASK_HISTORY - 1]);
    memmove(&jobs[1], jobs, (XZ_TASK_HISTORY - 1) * sizeof(jobs[0]));
    jobs[0] = j;
    *id = s->last_task_id = j->result.id;
    if (script) {
        ++s->status.lua_calls;
    } else {
        ++s->status.agent_calls;
    }
    return ESP_OK;
}

esp_err_t xz_task_submit(claw_xiaozhi_handle_t s, const char *session, const cJSON *rpc,
                         const xz_script_t *script, const char *input, uint32_t *id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = start_locked(s, session, rpc, script, input, id);
    xSemaphoreGive(s->mutex);
    return err;
}

static esp_err_t cancel_locked(xz_task_t j)
{
    if (j && j->result.phase == XZ_TASK_RUNNING) {
        if (j->lua_job[0]) {
            esp_err_t err = claw_lua_runtime_cancel(j->owner->lua, j->lua_job, &j->ctx);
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
    out->id = r->id;
    out->phase = r->phase;
    strlcpy(out->script, r->script, sizeof(out->script));
    // Only publish the last, terminal output.
    strlcpy(out->text, out->phase >= XZ_TASK_DONE ? r->text : "", sizeof(out->text));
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

void xz_agent_detach(claw_xiaozhi_handle_t s, uint32_t id, bool receipted)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[XZ_AGENT][0];
    if (j && j->result.id == id && !j->detached) {
        j->detached = true;
        j->hint_pending = receipted;
    }
    xSemaphoreGive(s->mutex);
}

void xz_agent_dismiss_hint(claw_xiaozhi_handle_t s, uint32_t id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[XZ_AGENT][0];
    if (j && j->result.id == id) {
        j->hint_pending = false;
    }
    xSemaphoreGive(s->mutex);
}

// A newer Agent request supersedes the hint, never the retained result. Claim
// once before publishing: a failed send may still have reached the peer.
uint32_t xz_agent_take_hint(claw_xiaozhi_handle_t s, const char *session)
{
    uint32_t id = 0;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[XZ_AGENT][0];
    if (j && j->hint_pending && !j->active && s->running && !atomic_load(&s->ending) &&
            j->ctx.session_id == s->status.generation && *session && !strcmp(session, j->rpc_session)) {
        j->hint_pending = false;
        int64_t admitted = j->ctx.deadline_us - XZ_AGENT_BUDGET_US;
        if (esp_timer_get_time() < admitted + XZ_AGENT_HINT_MS * 1000LL &&
                (j->result.phase == XZ_TASK_DONE || j->result.phase == XZ_TASK_FAILED)) {
            id = j->result.id;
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
            if (j->detached) {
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
        if (r->id == view->id && r->phase == view->phase) {
            return false;
        }
        snapshot(r, view);
        return true;
    }
    if (view->id) {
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
    xz_task_t j = s->jobs[XZ_AGENT][0];
    if (j && j->sid) {
        esp_err_t err = release_session(j);
        if (err != ESP_OK) {
            return err;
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
