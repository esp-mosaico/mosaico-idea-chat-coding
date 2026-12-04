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
struct xz_agent_job {
    claw_xiaozhi_handle_t owner;
    claw_execution_context_t ctx;
    char chat[28], correlation[48], rpc_session[XZ_SESSION_BYTES];
    cJSON *rpc_id;
    char *prompt;
    SemaphoreHandle_t wake, stopped;
    uint32_t sid;
    bool active, observer, detached, oversized;
    xz_agent_result_t result;
};

const char *xz_agent_phase_name(xz_agent_phase_t phase)
{
    static const char *const names[] = {"running", "cancelling", "done", "failed", "timeout", "cancelled"};
    return names[phase];
}

static void fail(xz_agent_job_t j, const char *reason)
{
    j->result.phase = XZ_AGENT_FAILED;
    strlcpy(j->result.text, reason, sizeof(j->result.text));
}

static bool observe(const agent_host_event_t *e, void *arg)
{
    xz_agent_job_t j = arg;
    claw_xiaozhi_handle_t s = j->owner;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    bool mine = j->sid && e->session_id == j->sid;
    // A stream may fail before TURN_STARTED has assigned a reply route.
    bool stream_failure = e->event && !e->turn_id && (e->event->kind == CLAW_AGENT_EVENT_KIND_ERROR ||
                                                      e->event->kind == CLAW_AGENT_EVENT_KIND_CLOSED);
    if (mine && j->result.phase == XZ_AGENT_RUNNING && e->event &&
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
                j->result.phase = XZ_AGENT_DONE;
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
            j->result.phase = XZ_AGENT_CANCELLING;
            break;
        case CLAW_AGENT_EVENT_KIND_CLOSED:
            fail(j, "Local Agent session closed");
            break;
        default:
            break;
        }
        if (j->result.phase != XZ_AGENT_RUNNING) {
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
static esp_err_t release_session(xz_agent_job_t j)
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

static void worker(void *arg)
{
    xz_agent_job_t j = arg;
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
    bool submit = j->result.phase == XZ_AGENT_RUNNING && !s->draining;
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
    if (j->result.phase == XZ_AGENT_RUNNING) {
        if (err != ESP_OK) {
            fail(j, esp_err_to_name(err));
        } else if (!submit) {
            j->result.phase = XZ_AGENT_CANCELLING;
        } else {
            j->result.phase = XZ_AGENT_TIMEOUT;
            strlcpy(j->result.text, "Agent task timed out", sizeof(j->result.text));
        }
    }
    xSemaphoreGive(s->mutex);
    err = release_session(j);
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (err != ESP_OK) {
        ESP_LOGW("xiaozhi", "Agent session cleanup failed: %s", esp_err_to_name(err));
    }
    if (j->result.phase == XZ_AGENT_CANCELLING) {
        if (err == ESP_OK) {
            j->result.phase = XZ_AGENT_CANCELLED;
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

static void dispose(xz_agent_job_t j)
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

static esp_err_t start_locked(claw_xiaozhi_handle_t s, const char *session, const cJSON *rpc, const char *text, uint32_t *id)
{
    if (s->draining || !s->enabled || s->last_task_id == INT32_MAX) {
        return ESP_ERR_INVALID_STATE;
    }
    for (size_t i = 0; i < XZ_AGENT_HISTORY && s->jobs[i]; ++i) {
        xz_agent_job_t j = s->jobs[i];
        if (j->ctx.session_id == s->status.generation && !strcmp(j->rpc_session, session) && xz_same_id(j->rpc_id, rpc)) {
            *id = j->result.id;
            return ESP_OK;
        }
    }
    if (s->jobs[0] && (s->jobs[0]->active || s->jobs[0]->sid)) {
        *id = s->jobs[0]->result.id;
        return ESP_ERR_NOT_FINISHED;
    }
    xz_agent_job_t j = heap_caps_calloc_prefer(1, sizeof(*j), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!j) {
        return ESP_ERR_NO_MEM;
    }
    j->owner = s;
    j->result.id = s->last_task_id + 1;
    j->active = true;
    j->rpc_id = cJSON_Duplicate(rpc, true);
    strlcpy(j->rpc_session, session, sizeof(j->rpc_session));
    j->prompt = strdup(text);
    j->wake = xSemaphoreCreateBinary();
    j->stopped = xSemaphoreCreateBinary();
    snprintf(j->chat, sizeof(j->chat), "voice-%" PRIu32, s->status.generation);
    snprintf(j->correlation, sizeof(j->correlation), "%s-agent-%" PRIu32, j->chat, j->result.id);
    j->ctx = (claw_execution_context_t) {
        .source = CLAW_EXECUTION_MCP, .session_id = s->status.generation,
        .principal = "xiaozhi", .channel = "xiaozhi", .chat_id = j->chat,
        .correlation_id = j->correlation, .tool_call_id = j->correlation,
        .deadline_us = esp_timer_get_time() + XZ_AGENT_BUDGET_US
    };
    const claw_task_config_t task = {
        .name = "xz_agent", .stack_size = XZ_AGENT_STACK_BYTES, .priority = 4,
        .core_id = tskNO_AFFINITY, .stack_policy = CLAW_TASK_STACK_INTERNAL_ONLY
    };
    if (!j->rpc_id || !j->prompt || !j->wake || !j->stopped || claw_task_create(&task, worker, j, NULL) != pdPASS) {
        dispose(j);
        return ESP_ERR_NO_MEM;
    }
    dispose(s->jobs[XZ_AGENT_HISTORY - 1]);
    memmove(&s->jobs[1], s->jobs, (XZ_AGENT_HISTORY - 1) * sizeof(s->jobs[0]));
    s->jobs[0] = j;
    *id = s->last_task_id = j->result.id;
    ++s->status.agent_calls;
    return ESP_OK;
}

esp_err_t xz_agent_submit(claw_xiaozhi_handle_t s, const char *session, const cJSON *rpc, const char *text, uint32_t *id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = start_locked(s, session, rpc, text, id);
    xSemaphoreGive(s->mutex);
    return err;
}

void xz_agent_cancel_locked(xz_agent_job_t j)
{
    if (j && j->result.phase == XZ_AGENT_RUNNING) {
        j->result.phase = XZ_AGENT_CANCELLING;
        xSemaphoreGive(j->wake);
    }
}

static void snapshot(const xz_agent_result_t *r, xz_agent_result_t *out)
{
    out->id = r->id;
    out->phase = r->phase;
    // Only publish the last, terminal output.
    strlcpy(out->text, out->phase >= XZ_AGENT_DONE ? r->text : "", sizeof(out->text));
}

esp_err_t xz_agent_get(claw_xiaozhi_handle_t s, uint32_t id, bool cancel, xz_agent_result_t *out)
{
    if (cancel && !id) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NOT_FOUND;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t i = 0; i < XZ_AGENT_HISTORY && s->jobs[i]; ++i) {
        xz_agent_job_t j = s->jobs[i];
        if (!id || id == j->result.id) {
            if (cancel) {
                xz_agent_cancel_locked(j);
            }
            snapshot(&j->result, out);
            err = ESP_OK;
            break;
        }
    }
    xSemaphoreGive(s->mutex);
    return err;
}

void xz_agent_detach(claw_xiaozhi_handle_t s, uint32_t id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->jobs[0] && s->jobs[0]->result.id == id) {
        s->jobs[0]->detached = true;
    }
    xSemaphoreGive(s->mutex);
}

const xz_agent_result_t *xz_agent_background_locked(claw_xiaozhi_handle_t s)
{
    for (size_t i = 0; i < XZ_AGENT_HISTORY && s->jobs[i]; ++i) {
        if (s->jobs[i]->detached) {
            return &s->jobs[i]->result;
        }
    }
    return NULL;
}

bool xz_agent_view_locked(claw_xiaozhi_handle_t s, xz_agent_result_t *view)
{
    const xz_agent_result_t *r = xz_agent_background_locked(s);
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

esp_err_t xz_agent_stop(claw_xiaozhi_handle_t s, int64_t deadline)
{
    // Admission and the voice worker have already drained. On timeout the
    // service stays alive and owns all jobs until the next stop attempt.
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_agent_job_t j = s->jobs[0];
    bool active = j && j->active;
    if (active) {
        xz_agent_cancel_locked(j);
    }
    xSemaphoreGive(s->mutex);
    if (active && !xSemaphoreTake(j->stopped, remaining(deadline))) {
        return ESP_ERR_TIMEOUT;
    }
    if (j && j->sid) {
        esp_err_t err = release_session(j);
        if (err != ESP_OK) {
            return err;
        }
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t i = 0; i < XZ_AGENT_HISTORY; ++i) {
        dispose(s->jobs[i]);
        s->jobs[i] = NULL;
    }
    xSemaphoreGive(s->mutex);
    return ESP_OK;
}
