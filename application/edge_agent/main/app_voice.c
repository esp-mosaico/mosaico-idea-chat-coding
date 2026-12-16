/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
// IM ingress and Agent egress meet here. A route admission never waits for
// inference. The channel owns one live delegation and one session operation.
#include "sdkconfig.h"
#if CONFIG_APP_XIAOZHI
#include "app_voice.h"
#include <stdlib.h>
#include <string.h>
#include "claw_im_session_command.h"
#include "claw_task.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define VOICE_CHAT "voice"
#define VOICE_WORK_STACK (12 * 1024)
#define VOICE_WORK_PRIORITY 4
#define VOICE_CANCEL_CONFIRM_US (3LL * 1000000)

typedef struct {
    claw_voice_prompt_t prompt;
    // Only the channel worker writes the input. Admission borrows its prepared title
    // until admitting clears, before the worker can commit or roll back the input.
    claw_im_public_input_t input;
    char *text;
    char correlation[sizeof(((agent_host_reply_route_t *)0)->correlation_id)];
    char output[sizeof(((claw_event_t *)0)->event_id)];
    uint32_t session, turn, approval;
    char tool[CLAW_XIAOZHI_TOOL_NAME];
    bool admitting, accepted, ended, delivered, changed;
    bool cancel_requested, cancel_sent;
    int64_t cancel_until;
    const char *session_error;
    agent_host_input_control_t admission;
    esp_err_t delivery;
    claw_voice_outcome_t outcome;
    claw_result_handle_t result;
} delegation_t;

struct app_voice {
    claw_im_public_sessions_t sessions;
    claw_im_gateway_handle_t gateway;
    // All mutable state is guarded by lock. Never enter the host, IM or
    // notification callbacks with this lock held.
    SemaphoreHandle_t lock, wake;
    bool worker, enabled;
    delegation_t *active;
    claw_router_native_request_t command;
};

static void discard(delegation_t *d)
{
    if (d) {
        claw_result_release(d->result);
        free(d->text);
        free(d);
    }
}

static bool running(const delegation_t *d)
{
    return d && d->outcome == CLAW_VOICE_PROGRESS;
}

static void settle(delegation_t *d, claw_voice_outcome_t outcome, const char *message)
{
    if (!running(d)) {
        return;
    }
    d->outcome = outcome;
    if (outcome != CLAW_VOICE_DONE) {
        claw_result_release(d->result);
        if (message && strlen(message) > d->prompt.max_text_bytes) {
            d->delivery = ESP_ERR_INVALID_SIZE;
            d->result = NULL;
        } else {
            d->result = message ? claw_result_take(CLAW_RESULT_TEXT, strdup(message)) : NULL;
            d->delivery = message && !d->result ? ESP_ERR_NO_MEM : ESP_OK;
        }
    }
}

// The final output and TURN_ENDED can arrive in either order.
static void finish_output(delegation_t *d)
{
    if (!d->ended) {
        return;
    }
    if (!d->output[0] && d->delivery == ESP_OK) {
        d->delivery = ESP_ERR_NOT_FOUND;
    }
    if (d->delivery != ESP_OK || d->delivered) {
        settle(d, CLAW_VOICE_DONE, NULL);
    }
}

static const char *delivery_error(const delegation_t *d)
{
    if (d->delivery == ESP_OK) {
        return NULL;
    }
    switch (d->delivery) {
    case ESP_ERR_INVALID_SIZE:
        return "result_too_large";
    case ESP_ERR_NO_MEM:
        return "no_memory";
    case ESP_ERR_TIMEOUT:
        return "delivery_timeout";
    default:
        return d->output[0] ? "not_delivered" : "no_output";
    }
}

static esp_err_t receive(const claw_im_gateway_message_t *message, void *ctx)
{
    app_voice_handle_t h = ctx;
    if (!message->message_id || !*message->message_id || strcmp(message->chat_id, VOICE_CHAT)) {
        return ESP_ERR_NOT_ALLOWED;
    }
    xSemaphoreTake(h->lock, portMAX_DELAY);
    delegation_t *d = h->active;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (running(d) && message->session_id == d->session && !strcmp(d->output, message->message_id) && !d->delivered) {
        d->delivered = true;
        if (strlen(message->message) > d->prompt.max_text_bytes) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            d->result = claw_result_take(CLAW_RESULT_TEXT, strdup(message->message));
            err = d->result ? ESP_OK : ESP_ERR_NO_MEM;
        }
        d->delivery = err;
        finish_output(d);
        xSemaphoreGive(h->wake);
    }
    xSemaphoreGive(h->lock);
    return err;
}

bool app_voice_event(app_voice_handle_t h, const agent_host_event_t *e, const char *outbound_id)
{
    if (!h) {
        return false;
    }
    const claw_agent_event_t *raw = e->event;
    bool voice = e->route && !strcmp(e->route->channel, CLAW_IM_CHANNEL_XIAOZHI);
    bool closed = e->kind == AGENT_HOST_DELETED || (raw && raw->kind == CLAW_AGENT_EVENT_KIND_CLOSED);
    bool failure = raw && raw->kind == CLAW_AGENT_EVENT_KIND_ERROR && !e->turn_id;
    if (!voice && !closed && !failure && e->kind != AGENT_HOST_RESPONDED) {
        return false;
    }
    // A voice approval must never become an IM permission binding.
    bool consumed = voice && raw && (raw->kind == CLAW_AGENT_EVENT_KIND_INPUT_REQUESTED ||
                                     raw->kind == CLAW_AGENT_EVENT_KIND_ERROR);
    xSemaphoreTake(h->lock, portMAX_DELAY);
    delegation_t *d = h->active;
    if (!running(d) || !d->session || d->session != e->session_id) {
        goto done;
    }
    if (e->kind == AGENT_HOST_RESPONDED && e->request_id == d->approval) {
        d->approval = 0;
        d->changed = true;
    } else if (closed || failure) {
        settle(d, CLAW_VOICE_FAILED, closed ? "Agent session closed" : "Agent stream failed");
    } else if (voice && raw && (d->accepted || d->admitting) && !strcmp(d->correlation, e->route->correlation_id)) {
        if (raw->kind == CLAW_AGENT_EVENT_KIND_TURN_STARTED &&
                raw->data.turn_started.origin == CLAW_AGENT_TURN_ORIGIN_USER && !d->turn) {
            d->turn = e->turn_id;
        }
        if (!d->turn || d->turn != e->turn_id) {
            goto done;
        }
        switch (raw->kind) {
        case CLAW_AGENT_EVENT_KIND_OUTPUT_END:
            strlcpy(d->output, outbound_id ? outbound_id : "", sizeof(d->output));
            claw_result_release(d->result);
            d->result = NULL;
            d->delivered = false;
            d->delivery = ESP_OK;
            break;
        case CLAW_AGENT_EVENT_KIND_TURN_ENDED:
            d->ended = true;
            d->approval = 0;
            finish_output(d);
            break;
        case CLAW_AGENT_EVENT_KIND_ERROR:
            if (e->delivery_error != ESP_OK) {
                // The host could not aggregate this output. A later output
                // may still replace it before the actor ends the turn.
                d->output[0] = 0;
                claw_result_release(d->result);
                d->result = NULL;
                d->delivered = false;
                d->delivery = e->delivery_error;
            } else {
                settle(d, CLAW_VOICE_FAILED, raw->data.error.message ? raw->data.error.message : "Agent failed");
            }
            break;
        case CLAW_AGENT_EVENT_KIND_INPUT_REQUESTED: {
            d->approval = e->request_id;
            const char *name = raw->data.input_requested.tool_call.name;
            strlcpy(d->tool, name ? name : "", sizeof(d->tool));
            d->changed = true;
            break;
        }
        case CLAW_AGENT_EVENT_KIND_CANCELLED:
        case CLAW_AGENT_EVENT_KIND_INTERRUPTED:
            settle(d, CLAW_VOICE_CANCELLED, NULL);
            break;
        default:
            break;
        }
    }
    if (d->changed || !running(d)) {
        xSemaphoreGive(h->wake);
    }
done:
    xSemaphoreGive(h->lock);
    return consumed;
}

void app_voice_route_finished(app_voice_handle_t h, const claw_event_t *event, esp_err_t err)
{
    if (!h) {
        return;
    }
    xSemaphoreTake(h->lock, portMAX_DELAY);
    delegation_t *d = h->active;
    if (running(d) && d->session == event->session_id && !strcmp(d->correlation, event->correlation_id)) {
        if (!strcmp(event->source, CLAW_IM_CHANNEL_XIAOZHI) && !d->admitting && !d->accepted) {
            settle(d, CLAW_VOICE_FAILED, err == ESP_OK ? "Router did not send the prompt to Agent" : esp_err_to_name(err));
        } else if (d->output[0] && !strcmp(event->event_id, d->output) && !d->delivered) {
            d->delivery = err == ESP_OK ? ESP_ERR_NOT_FOUND : err;
            finish_output(d);
        }
        xSemaphoreGive(h->wake);
    }
    xSemaphoreGive(h->lock);
}

static bool admission_stopped(void *ctx)
{
    app_voice_handle_t h = ctx;
    xSemaphoreTake(h->lock, portMAX_DELAY);
    delegation_t *d = h->active;
    bool stopped = !running(d) || d->cancel_requested || esp_timer_get_time() >= d->prompt.deadline_us;
    agent_host_input_control_t request = d->admission;
    xSemaphoreGive(h->lock);
    return stopped || (request.stop_requested && request.stop_requested(request.stop_ctx));
}

static void admitted(esp_err_t err, void *ctx)
{
    app_voice_handle_t h = ctx;
    xSemaphoreTake(h->lock, portMAX_DELAY);
    delegation_t *d = h->active;
    agent_host_input_control_t request = d->admission;
    if (err == ESP_OK && running(d) && !d->cancel_requested) {
        // Keep admitting set until this nonblocking notice returns. The channel
        // worker cannot retire d or send a terminal notification in the meantime.
        const claw_voice_update_t update = {
            .outcome = CLAW_VOICE_ADMITTED, .session_id = d->session, .title = d->input.info.title
        };
        xSemaphoreGive(h->lock);
        d->prompt.notify(d->prompt.ctx, &update);
        xSemaphoreTake(h->lock, portMAX_DELAY);
    }
    d->admitting = false;
    d->accepted = err == ESP_OK;
    if (err != ESP_OK && d->cancel_requested) {
        settle(d, CLAW_VOICE_CANCELLED, NULL);
    } else if (err == ESP_ERR_TIMEOUT || esp_timer_get_time() >= d->prompt.deadline_us) {
        settle(d, CLAW_VOICE_TIMEOUT, "Agent task timed out");
    } else if (err != ESP_OK) {
        settle(d, CLAW_VOICE_FAILED, esp_err_to_name(err));
    }
    xSemaphoreGive(h->wake);
    xSemaphoreGive(h->lock);
    request.complete(err, request.complete_ctx);
}

esp_err_t app_voice_input(app_voice_handle_t h, const claw_execution_context_t *ctx,
                          const char *text, const agent_host_input_control_t *control)
{
    if (!h || !ctx || !text || !*text || !control || !control->complete || ctx->request_id ||
            !ctx->channel || strcmp(ctx->channel, CLAW_IM_CHANNEL_XIAOZHI) ||
            !ctx->chat_id || strcmp(ctx->chat_id, VOICE_CHAT) || !ctx->correlation_id || !ctx->session_id ||
            ctx->source != CLAW_EXECUTION_ROUTER || ctx->event_hops) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!xSemaphoreTake(h->lock, 0)) {
        return ESP_ERR_NOT_FINISHED;
    }
    delegation_t *d = h->active;
    if (!running(d) || d->cancel_requested || d->session != ctx->session_id || strcmp(d->correlation, ctx->correlation_id) ||
            d->admitting || d->accepted) {
        xSemaphoreGive(h->lock);
        return ESP_ERR_NOT_FOUND;
    }
    d->admitting = true;
    d->admission = *control;
    const agent_host_input_control_t admission = {
        .exclusive = true, .stop_requested = admission_stopped, .stop_ctx = h, .deadline_us = control->deadline_us,
        .complete = admitted, .complete_ctx = h
    };
    xSemaphoreGive(h->lock);
    esp_err_t err = agent_host_session_input_async(h->sessions.agent, ctx, (uint32_t)ctx->session_id, 0, text, &admission);
    if (err != ESP_OK) {
        xSemaphoreTake(h->lock, portMAX_DELAY);
        d->admitting = false;
        if (d->cancel_requested) {
            settle(d, CLAW_VOICE_CANCELLED, NULL);
        } else if (err == ESP_ERR_TIMEOUT || esp_timer_get_time() >= d->prompt.deadline_us) {
            settle(d, CLAW_VOICE_TIMEOUT, "Agent task timed out");
        } else if (err == AGENT_HOST_ERR_BUSY) {
            settle(d, CLAW_VOICE_BUSY, "Session busy. No input submitted.");
        } else if (err != ESP_ERR_NOT_FINISHED) {
            settle(d, CLAW_VOICE_FAILED, esp_err_to_name(err));
        }
        xSemaphoreGive(h->wake);
        xSemaphoreGive(h->lock);
    }
    return err;
}

static void prepare(app_voice_handle_t h, delegation_t *d)
{
    esp_err_t err = claw_im_public_session_prepare(&h->sessions, d->prompt.target, &d->input);
    xSemaphoreTake(h->lock, portMAX_DELAY);
    if (err == ESP_OK) {
        d->session = d->input.info.session_id;
    }
    bool publish = err == ESP_OK && running(d) && esp_timer_get_time() < d->prompt.deadline_us;
    xSemaphoreGive(h->lock);
    if (publish) {
        const claw_im_gateway_inbound_event_t message = {
            .source = CLAW_IM_CHANNEL_XIAOZHI, .channel = CLAW_IM_CHANNEL_XIAOZHI, .chat_id = VOICE_CHAT,
            .message_id = d->correlation, .content_type = "text", .text = d->text, .session_id = d->session
        };
        err = claw_im_gateway_publish_inbound(h->gateway, &message);
    }
    if (err != ESP_OK) {
        xSemaphoreTake(h->lock, portMAX_DELAY);
        settle(d, CLAW_VOICE_FAILED, esp_err_to_name(err));
        xSemaphoreGive(h->lock);
    }
}

// Never persist from the Agent callback. No session change is visible until
// admission completes. A rejected first prompt never publishes its temporary ID.
static void finish_session(app_voice_handle_t h, delegation_t *d)
{
    esp_err_t err = claw_im_public_session_finish(&h->sessions, &d->input, d->text, d->accepted);
    if (err != ESP_OK) {
        d->session_error = d->accepted ? "session_save_failed" : "session_cleanup_failed";
    }
    free(d->text);
    d->text = NULL;
    if (d->accepted) {
        const claw_voice_update_t update = {
            .session_id = d->session, .title = d->input.info.title, .session_error = d->session_error
        };
        d->prompt.notify(d->prompt.ctx, &update);
    }
}

static void run_session_command(app_voice_handle_t h, const claw_router_native_request_t *request)
{
    if (request->stop_requested(request->ctx)) {
        request->complete(request->ctx, ESP_ERR_TIMEOUT, NULL);
        return;
    }
    cJSON *args = cJSON_Parse(request->event->payload_json), *out = NULL;
    esp_err_t err = args ? claw_im_public_session_command(&h->sessions, args, &out) : ESP_ERR_NO_MEM;
    cJSON_Delete(args);
    if (err != ESP_OK) {
        out = cJSON_CreateObject();
        if (!out || !cJSON_AddStringToObject(out, "code", err == ESP_ERR_INVALID_ARG ? "invalid_params" : "tool_failed") ||
                !cJSON_AddStringToObject(out, "message", esp_err_to_name(err))) {
            cJSON_Delete(out);
            request->complete(request->ctx, ESP_ERR_NO_MEM, NULL);
            return;
        }
    }
    claw_result_handle_t value = claw_result_take(err == ESP_OK ? CLAW_RESULT_VALUE : CLAW_RESULT_ERROR, cJSON_PrintUnformatted(out));
    cJSON_Delete(out);
    request->complete(request->ctx, value ? err : ESP_ERR_NO_MEM, value);
}

static esp_err_t interrupt_turn(app_voice_handle_t h, const delegation_t *d)
{
    const claw_execution_context_t route = {
        .source = CLAW_EXECUTION_SERVICE, .principal = CLAW_IM_CHANNEL_XIAOZHI,
        .channel = CLAW_IM_CHANNEL_XIAOZHI, .chat_id = VOICE_CHAT, .correlation_id = d->correlation
    };
    return agent_host_session_cancel_exclusive(h->sessions.agent, &route, d->session);
}

static void retire(app_voice_handle_t h, delegation_t *d)
{
    if (d->accepted && !d->ended && d->outcome == CLAW_VOICE_TIMEOUT && !d->cancel_sent) {
        esp_err_t err = interrupt_turn(h, d);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            ESP_LOGW("app_voice", "Timeout interrupt failed: %s", esp_err_to_name(err));
        }
    }
    const claw_voice_update_t update = {
        .outcome = d->outcome, .session_id = d->accepted || !d->input.created ? d->session : 0,
        .result = d->result, .delivery_error = delivery_error(d), .session_error = d->session_error
    };
    d->prompt.notify(d->prompt.ctx, &update);
    discard(d);
}

// Keep the route alive until the stream confirms interruption or an actual
// result wins the race. A missing route alone proves neither outcome.
static int64_t check_deadline(delegation_t *d)
{
    int64_t deadline = d->prompt.deadline_us;
    if (d->cancel_sent && !d->ended && d->cancel_until < deadline) {
        deadline = d->cancel_until;
    }
    int64_t remaining = deadline - esp_timer_get_time();
    if (running(d) && remaining <= 0 && !d->admitting) {
        if (d->ended) {
            d->delivery = ESP_ERR_TIMEOUT;
            finish_output(d);
        } else if (d->cancel_sent) {
            settle(d, CLAW_VOICE_UNKNOWN, "Cancellation unconfirmed. Check the original session before retrying.");
        } else {
            settle(d, CLAW_VOICE_TIMEOUT, "Agent task timed out");
        }
    }
    return remaining;
}

// A shared channel worker serializes catalog writes and emits notifications.
// It sleeps during inference and exits when neither queue has pending work.
static void channel_worker(void *arg)
{
    app_voice_handle_t h = arg;
    for (;;) {
        xSemaphoreTake(h->lock, portMAX_DELAY);
        delegation_t *d = h->active;
        int64_t remaining = d ? check_deadline(d) : 0;
        if (d && d->session && d->text && !d->admitting && (d->accepted || !running(d))) {
            xSemaphoreGive(h->lock);
            finish_session(h, d);
        } else if (d && !running(d) && !d->admitting) {
            h->active = NULL;
            xSemaphoreGive(h->lock);
            retire(h, d);
        } else if (running(d) && d->cancel_requested && d->accepted && !d->cancel_sent && !d->ended) {
            // Admission or a catalog write may have taken longer than the
            // grace period. Start it only when we actually send the interrupt.
            d->cancel_sent = true;
            d->cancel_until = esp_timer_get_time() + VOICE_CANCEL_CONFIRM_US;
            xSemaphoreGive(h->lock);
            esp_err_t err = interrupt_turn(h, d);
            if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
                xSemaphoreTake(h->lock, portMAX_DELAY);
                settle(d, CLAW_VOICE_UNKNOWN, "Unable to confirm Agent cancellation. Check the original session.");
                xSemaphoreGive(h->lock);
            }
        } else if (running(d) && !d->session) {
            xSemaphoreGive(h->lock);
            prepare(h, d);
        } else if (h->command.complete) {
            claw_router_native_request_t request = h->command;
            h->command = (claw_router_native_request_t) {
                0
            };
            xSemaphoreGive(h->lock);
            run_session_command(h, &request);
        } else if (d && d->changed && d->accepted) {
            d->changed = false;
            char tool[sizeof(d->tool)];
            strlcpy(tool, d->tool, sizeof(tool));
            const claw_voice_update_t update = {.session_id = d->session, .request_id = d->approval, .approval_tool = tool};
            xSemaphoreGive(h->lock);
            d->prompt.notify(d->prompt.ctx, &update);
        } else if (d) {
            TickType_t ticks = running(d) && remaining > 0 ? pdMS_TO_TICKS((remaining + 999) / 1000) + 1 : portMAX_DELAY;
            xSemaphoreGive(h->lock);
            xSemaphoreTake(h->wake, ticks);
        } else {
            h->worker = false;
            xSemaphoreGive(h->lock);
            claw_task_delete(NULL);
            return;
        }
    }
}

static esp_err_t wake_locked(app_voice_handle_t h)
{
    if (h->worker) {
        xSemaphoreGive(h->wake);
        return ESP_OK;
    }
    const claw_task_config_t task = {
        .name = "im_sessions", .stack_size = VOICE_WORK_STACK, .priority = VOICE_WORK_PRIORITY,
        .core_id = tskNO_AFFINITY, .stack_policy = CLAW_TASK_STACK_PREFER_PSRAM
    };
    h->worker = claw_task_create(&task, channel_worker, h, NULL) == pdPASS;
    return h->worker ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t publish(void *ctx, const claw_voice_prompt_t *prompt)
{
    app_voice_handle_t h = ctx;
    delegation_t *d = calloc(1, sizeof(*d));
    if (!d) {
        return ESP_ERR_NO_MEM;
    }
    d->prompt = *prompt;
    d->prompt.text = d->prompt.correlation = NULL;
    d->text = strdup(prompt->text);
    if (!d->text || strlcpy(d->correlation, prompt->correlation, sizeof(d->correlation)) >= sizeof(d->correlation)) {
        discard(d);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(h->lock, portMAX_DELAY);
    esp_err_t err = !h->enabled || h->active ? ESP_ERR_INVALID_STATE : wake_locked(h);
    if (err == ESP_OK) {
        h->active = d;
    } else {
        discard(d);
    }
    xSemaphoreGive(h->lock);
    return err;
}

static void cancel(void *ctx, uint32_t id)
{
    app_voice_handle_t h = ctx;
    xSemaphoreTake(h->lock, portMAX_DELAY);
    delegation_t *d = h->active;
    if (running(d) && d->prompt.id == id && !d->cancel_requested) {
        d->cancel_requested = true;
        if (!d->accepted && !d->admitting) {
            // Before admission this channel can guarantee that no input will run.
            settle(d, CLAW_VOICE_CANCELLED, NULL);
        }
        xSemaphoreGive(h->wake);
    }
    xSemaphoreGive(h->lock);
}

static esp_err_t sessions(void *ctx, const claw_router_native_request_t *request)
{
    app_voice_handle_t h = ctx;
    if (!xSemaphoreTake(h->lock, 0)) {
        return ESP_ERR_NOT_FINISHED;
    }
    esp_err_t err = !h->enabled ? ESP_ERR_INVALID_STATE : h->command.complete ? ESP_ERR_NOT_FINISHED : wake_locked(h);
    if (err == ESP_OK) {
        h->command = *request;
    }
    xSemaphoreGive(h->lock);
    return err;
}

static bool title(void *ctx, uint32_t id, char *dst, size_t capacity)
{
    app_voice_handle_t h = ctx;
    return claw_im_catalog_try_title(h->sessions.catalog, id, dst, capacity);
}

static esp_err_t enable(void *ctx, bool enabled)
{
    app_voice_handle_t h = ctx;
    esp_err_t err = claw_im_gateway_set_platform_enabled(h->gateway, CLAW_IM_CHANNEL_XIAOZHI, enabled);
    if (err == ESP_OK) {
        xSemaphoreTake(h->lock, portMAX_DELAY);
        h->enabled = enabled;
        xSemaphoreGive(h->lock);
    }
    return err;
}

claw_voice_channel_t app_voice_channel(app_voice_handle_t h)
{
    return (claw_voice_channel_t) {
        .ctx = h, .publish = publish, .cancel = cancel, .enable = enable, .title = title,
        .sessions = sessions, .is_command = claw_im_session_command_matches
    };
}

esp_err_t app_voice_create(const app_voice_config_t *cfg, app_voice_handle_t *out)
{
    if (!cfg || !cfg->gateway || !cfg->sessions || !cfg->agent || !cfg->catalog || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    app_voice_handle_t h = calloc(1, sizeof(*h));
    if (!h) {
        return ESP_ERR_NO_MEM;
    }
    h->gateway = cfg->gateway;
    h->sessions = (claw_im_public_sessions_t) {
        .agent = cfg->agent, .sessions = cfg->sessions, .catalog = cfg->catalog,
        .channel = CLAW_IM_CHANNEL_XIAOZHI, .chat = VOICE_CHAT
    };
    h->lock = xSemaphoreCreateMutex();
    h->wake = xSemaphoreCreateBinary();
    const claw_im_gateway_platform_ops_t ops = {.send_message = receive};
    const claw_im_gateway_platform_config_t platform = {.channel = CLAW_IM_CHANNEL_XIAOZHI, .ops = &ops, .user_ctx = h};
    esp_err_t err = h->lock && h->wake ? claw_im_gateway_register_platform(h->gateway, &platform) : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        if (h->lock) {
            vSemaphoreDelete(h->lock);
        }
        if (h->wake) {
            vSemaphoreDelete(h->wake);
        }
        free(h);
        return err;
    }
    *out = h;
    return ESP_OK;
}

esp_err_t app_voice_delete(app_voice_handle_t h)
{
    if (!h) {
        return ESP_OK;
    }
    xSemaphoreTake(h->lock, portMAX_DELAY);
    bool busy = h->active || h->worker || h->command.complete || h->enabled;
    xSemaphoreGive(h->lock);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = claw_im_gateway_unregister_platform(h->gateway, CLAW_IM_CHANNEL_XIAOZHI);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return err;
    }
    vSemaphoreDelete(h->lock);
    vSemaphoreDelete(h->wake);
    free(h);
    return ESP_OK;
}
#endif
