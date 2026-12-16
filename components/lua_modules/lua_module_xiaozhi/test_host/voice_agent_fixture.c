/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "voice_agent_fixture.h"
#include "xiaozhi_internal.h"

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

esp_err_t claw_im_session_select_if_current(claw_im_session_handle_t h, const char *channel, const char *chat_id,
                                            uint32_t id, uint32_t expected)
{
    assert(!strcmp(channel, "xiaozhi") && !strcmp(chat_id, "voice"));
    atomic_compare_exchange_strong(&h->selected, &expected, id);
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

esp_err_t agent_host_session_discard_unused(agent_host_handle_t host, const claw_execution_context_t *ctx, uint32_t id)
{
    assert(host->submitted != id);
    return agent_host_session_delete(host, ctx, id);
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
    if (atomic_load(&host->lose_cancel)) {
        host_advance_time(4000000);
        return ESP_ERR_NOT_FOUND;
    }
    if (atomic_load(&host->delay_cancel)) {
        return ESP_OK;
    }
    agent_host_reply_route_t route = {0};
    strcpy(route.channel, ctx->channel);
    strlcpy(route.correlation_id, ctx->correlation_id, sizeof(route.correlation_id));
    const claw_agent_event_t event = {.kind = CLAW_AGENT_EVENT_KIND_INTERRUPTED};
    agent_host_event_t view = {.event = &event, .route = &route, .session_id = id, .turn_id = 1};
    app_voice_event(host->voice, &view, NULL);
    return ESP_OK;
}

static esp_err_t route_input(void *arg, const claw_event_router_input_t *input,
                             const claw_event_router_action_context_t *action)
{
    struct agent_host_t *host = arg;
    const agent_host_input_control_t control = {
        .stop_requested = action->stop_requested, .stop_ctx = action->stop_ctx,
        .deadline_us = action->execution->deadline_us,
        .complete = action->complete, .complete_ctx = action->complete_ctx
    };
    return app_voice_input(host->voice, action->execution, input->text, &control);
}

static void route_finished(const claw_event_t *event, const claw_event_router_result_t *result,
                           const claw_execution_context_t *execution, void *arg)
{
    struct agent_host_t *host = arg;
    if (execution->source == CLAW_EXECUTION_ROUTER && !strcmp(event->event_type, "message")) {
        app_voice_route_finished(host->voice, event, result->last_error);
    }
}

void voice_fixture_routes(claw_event_router_config_t *config, agent_host_handle_t host)
{
    config->action_ctx = config->user_ctx = host;
    config->agent_input = route_input;
    config->on_result = route_finished;
}

esp_err_t voice_fixture_inbound(const claw_im_gateway_inbound_event_t *msg, void *arg)
{
    struct agent_host_t *host = arg;
    assert(msg->session_id && !strcmp(msg->source, "xiaozhi"));
    if (!strcmp(msg->text, "reject ingress")) {
        return ESP_ERR_NO_MEM;
    }
    claw_event_t event = {
        .event_type = "message", .session_policy = CLAW_SESSION_POLICY_CHAT, .session_id = msg->session_id,
        .text = (char *)msg->text, .payload_json = "{}"
    };
    strlcpy(event.source, msg->source, sizeof(event.source));
    strlcpy(event.source_channel, msg->channel, sizeof(event.source_channel));
    strlcpy(event.chat_id, msg->chat_id, sizeof(event.chat_id));
    strlcpy(event.content_type, msg->content_type, sizeof(event.content_type));
    strlcpy(event.event_id, msg->message_id, sizeof(event.event_id));
    strlcpy(event.message_id, msg->message_id, sizeof(event.message_id));
    strlcpy(event.correlation_id, msg->message_id, sizeof(event.correlation_id));
    return claw_event_router_publish_native(host->router, &event, "native-voice");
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
    if (!strcmp(text, "aggregation failure")) {
        event.kind = CLAW_AGENT_EVENT_KIND_ERROR;
        e.delivery_error = ESP_ERR_NO_MEM;
        assert(app_voice_event(host->voice, &e, NULL));
        event.kind = CLAW_AGENT_EVENT_KIND_TURN_ENDED;
        e.delivery_error = ESP_OK;
        app_voice_event(host->voice, &e, NULL);
        return ESP_OK;
    }
    if (!strcmp(text, "fail")) {
        event.kind = CLAW_AGENT_EVENT_KIND_ERROR;
        event.data.error.message = "Model error";
        assert(app_voice_event(host->voice, &e, NULL));
        return ESP_OK;
    }
    if (!strcmp(text, "timeout")) {
        host_advance_time(301LL * 1000000);
        claw_event_t routed = {.session_id = id, .source = "xiaozhi"};
        strcpy(routed.correlation_id, ctx->correlation_id);
        app_voice_route_finished(host->voice, &routed, ESP_OK);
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
    if (!strcmp(text, "oversize")) {
        char large[XZ_TOOL_RESULT_BYTES + 1];
        memset(large, 'x', sizeof(large) - 1);
        large[sizeof(large) - 1] = 0;
        msg.message = large;
        assert(claw_im_gateway_send_message(host->gateway, &msg) == ESP_ERR_INVALID_SIZE);
    } else {
        assert(claw_im_gateway_send_message(host->gateway, &msg) == ESP_OK);
    }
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
    // Agent Host reports acceptance before draining the stream. Rejection
    // must produce no turn and no public session.
    bool reject = !strcmp(work->text, "reject actor");
    if (atomic_load(&work->host->hold_admission)) {
        atomic_store(&work->host->admission_started, true);
        while (atomic_load(&work->host->hold_admission)) {
            usleep(1000);
        }
    }
    work->control.complete(reject ? ESP_FAIL : ESP_OK, work->control.complete_ctx);
    if (!reject) {
        assert(emit_turn(work->host, &ctx, work->id, work->text) == ESP_OK);
    }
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
