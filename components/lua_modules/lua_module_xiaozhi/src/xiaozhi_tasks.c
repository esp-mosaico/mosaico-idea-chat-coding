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
#include "esp_timer.h"

#define XZ_AGENT_BUDGET_US (300LL * 1000000)
#define XZ_DELIVERY_TOO_LARGE "result_too_large"
#define XZ_DELIVERY_NO_MEMORY "no_memory"

// The voice mutex protects progress and receipt references. The transport
// owns admission, cancellation and delivery until its terminal notification.
struct xz_task {
    claw_xiaozhi_handle_t owner;
    uint32_t generation;
    char rpc_session[XZ_SESSION_BYTES];
    SemaphoreHandle_t stopped;
    int64_t completed_us;
    bool active, hint_pending;
    // Published once by the Agent worker. The voice mutex protects all later updates.
    atomic_uint admitted_session;
    char admitted_title[CLAW_XIAOZHI_TITLE_BYTES];
    xz_task_result_t result;
};

const char *xz_task_phase_name(xz_task_phase_t phase)
{
    static const char *const names[] = {"pending", "running", "cancelling", "done", "failed", "timeout", "cancelled", "busy", "unknown"};
    return names[phase];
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

// Caller holds the voice mutex. A late admission cannot undo cancellation or
// overwrite the channel worker's final title, error or approval request.
static void observe_admission_locked(xz_task_t job)
{
    xz_task_result_t *result = &job->result;
    if (result->phase >= XZ_TASK_DONE || result->claw_session_id) {
        return;
    }
    uint32_t id = atomic_load_explicit(&job->admitted_session, memory_order_acquire);
    if (id) {
        result->claw_session_id = id;
        strlcpy(result->title, job->admitted_title, sizeof(result->title));
        if (result->phase == XZ_TASK_PENDING) {
            result->phase = XZ_TASK_RUNNING;
        }
    }
}

static void agent_update(void *ctx, const claw_voice_update_t *update)
{
    xz_task_t job = ctx;
    if (update->outcome == CLAW_VOICE_ADMITTED) {
        strlcpy(job->admitted_title, update->title ? update->title : "", sizeof(job->admitted_title));
        atomic_store_explicit(&job->admitted_session, update->session_id, memory_order_release);
        return;
    }
    claw_xiaozhi_handle_t s = job->owner;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_result_t *result = &job->result;
    result->claw_session_id = update->session_id;
    if (result->phase == XZ_TASK_PENDING && update->session_id) {
        result->phase = XZ_TASK_RUNNING;
    }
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
        xz_task_drop_payload(&j->result);
        free(j);
    }
}

static esp_err_t start_locked(claw_xiaozhi_handle_t s, const char *session,
                              const char *input, uint32_t target, uint32_t *id)
{
    if (s->draining || !s->enabled || atomic_load(&s->ending) || s->last_task_id == INT32_MAX) {
        return ESP_ERR_INVALID_STATE;
    }
    xz_task_t *jobs = s->jobs;
    if (jobs[0] && jobs[0]->active) {
        *id = jobs[0]->result.id;
        return ESP_ERR_NOT_FINISHED;
    }
    xz_task_t j = heap_caps_calloc_prefer(1, sizeof(*j), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!j) {
        return ESP_ERR_NO_MEM;
    }
    j->owner = s;
    atomic_init(&j->admitted_session, 0);
    j->result.phase = XZ_TASK_PENDING;
    j->result.id = s->last_task_id + 1;
    j->active = true;
    strlcpy(j->rpc_session, session, sizeof(j->rpc_session));
    j->stopped = xSemaphoreCreateBinary();
    if (!j->stopped) {
        dispose(j);
        return ESP_ERR_NO_MEM;
    }
    j->generation = s->status.generation;
    char correlation[48];
    snprintf(correlation, sizeof(correlation), "voice-%" PRIu32 "-agent-%" PRIu32, j->generation, j->result.id);
    const claw_voice_prompt_t prompt = {
        .id = j->result.id, .target = target, .text = input, .correlation = correlation,
        .deadline_us = esp_timer_get_time() + XZ_AGENT_BUDGET_US, .max_text_bytes = XZ_TOOL_RESULT_BYTES - 1,
        .notify = agent_update, .ctx = j
    };
    esp_err_t err = s->channel.publish(s->channel.ctx, &prompt);
    if (err != ESP_OK) {
        dispose(j);
        return err;
    }
    dispose(jobs[XZ_TASK_HISTORY - 1]);
    memmove(&jobs[1], jobs, (XZ_TASK_HISTORY - 1) * sizeof(jobs[0]));
    jobs[0] = j;
    *id = s->last_task_id = j->result.id;
    ++s->status.agent_calls;
    return ESP_OK;
}

esp_err_t xz_task_submit(claw_xiaozhi_handle_t s, const char *session,
                         const char *input, uint32_t target, uint32_t *id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = start_locked(s, session, input, target, id);
    xSemaphoreGive(s->mutex);
    return err;
}

void xz_tasks_cancel_locked(claw_xiaozhi_handle_t s)
{
    xz_task_t job = s->jobs[0];
    if (job && (job->result.phase == XZ_TASK_PENDING || job->result.phase == XZ_TASK_RUNNING)) {
        s->channel.cancel(s->channel.ctx, job->result.id);
        job->result.phase = XZ_TASK_CANCELLING;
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

esp_err_t xz_task_get(claw_xiaozhi_handle_t s, uint32_t id, bool cancel, xz_task_result_t *out)
{
    if (cancel && !id) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NOT_FOUND;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[i]; ++i) {
        xz_task_t j = s->jobs[i];
        if (!id || id == j->result.id) {
            observe_admission_locked(j);
            if (cancel && j->active) {
                xz_tasks_cancel_locked(s);
            }
            err = ESP_OK;
            snapshot(&j->result, out);
            break;
        }
    }
    xSemaphoreGive(s->mutex);
    return err;
}

void xz_task_detach(claw_xiaozhi_handle_t s, uint32_t id, bool receipted)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[0];
    if (j && j->result.id == id && !j->result.detached) {
        j->result.detached = true;
        j->hint_pending = receipted;
    }
    xSemaphoreGive(s->mutex);
}

void xz_task_dismiss_hint(claw_xiaozhi_handle_t s, uint32_t id)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[i]; ++i) {
        xz_task_t j = s->jobs[i];
        if (j->result.id == id) {
            j->hint_pending = false;
            break;
        }
    }
    xSemaphoreGive(s->mutex);
}

// Claim once before publishing. Even a failed send may have reached the peer.
uint32_t xz_task_take_hint(claw_xiaozhi_handle_t s, const char *session)
{
    uint32_t id = 0;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t j = s->jobs[0];
    if (j && j->hint_pending && !j->active && s->running && !atomic_load(&s->ending) &&
            j->generation == s->status.generation && *session && !strcmp(session, j->rpc_session)) {
        j->hint_pending = false;
        if (esp_timer_get_time() - j->completed_us < XZ_TASK_HINT_MS * 1000LL &&
                (j->result.phase == XZ_TASK_DONE || j->result.phase == XZ_TASK_FAILED || j->result.phase == XZ_TASK_TIMEOUT)) {
            id = j->result.id;
        }
    }
    xSemaphoreGive(s->mutex);
    return id;
}

const xz_task_result_t *xz_task_background_locked(claw_xiaozhi_handle_t s)
{
    for (size_t i = 0; i < XZ_TASK_HISTORY && s->jobs[i]; ++i) {
        if (s->jobs[i]->result.detached) {
            observe_admission_locked(s->jobs[i]);
            return &s->jobs[i]->result;
        }
    }
    return NULL;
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
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    xz_task_t job = s->jobs[0];
    bool active = job && job->active;
    xz_tasks_cancel_locked(s);
    xSemaphoreGive(s->mutex);
    if (active && !xSemaphoreTake(job->stopped, remaining(deadline))) {
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    for (size_t i = 0; i < XZ_TASK_HISTORY; ++i) {
        dispose(s->jobs[i]);
        s->jobs[i] = NULL;
    }
    xSemaphoreGive(s->mutex);
    return ESP_OK;
}
