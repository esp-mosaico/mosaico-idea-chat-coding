/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <stdlib.h>
#include <string.h>
#include "audio_hub.h"
#include "claw_task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#define XZ_CONNECT_MS 25000
#define XZ_IDLE_MS 120000
#define XZ_DRAIN_MS 10000
#define XZ_POLL_MS 10
#define XZ_IDLE_POLL_MS 1000
#define XZ_RETRY_FIRST_MS 3000
#define XZ_RETRY_MAX_MS 60000
// MQTT turn control and UDP audio may arrive in a different order.
#define XZ_UDP_TAIL_MS 300
// Keep bursts in compressed form. Start early when three frames arrive
// together, and cap the added latency for a paced or short reply.
#define XZ_PLAY_SLOTS 48
#define XZ_PREFILL_FRAMES 3
#define XZ_PREFILL_MS ((XZ_PREFILL_FRAMES - 1) * XZ_FRAME_MS)
// The 60 ms Opus encoder has a large automatic scratch buffer on RISC-V.
#define XZ_STACK_BYTES (32 * 1024)

// The worker keeps this across conversations. The transport borrows ep until closed.
typedef struct {
    xz_endpoint_t *ep;
    xz_transport_t mqtt;
} connection_t;

typedef struct {
    claw_xiaozhi_handle_t owner;
    xz_transport_t net;
    xz_audio_t audio;
    xz_tools_t tools;
    char session[XZ_SESSION_BYTES];
    int64_t resume_at_us, prefill_until_us;
    // The conversation worker owns these packets until playback or teardown.
    xz_packet_t *play[XZ_PLAY_SLOTS];
    unsigned head, queued;
    bool joined, listening, awaiting_reply, finished, udp_audio;
} conversation_t;

void xz_state(claw_xiaozhi_handle_t s, const char *state, esp_err_t error)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (!atomic_load(&s->ending)) {
        strlcpy(s->status.state, state, sizeof(s->status.state));
    }
    if (s->chat && !strcmp(state, "listening")) {
        s->chat->waiting = false;
    }
    s->status.error = error;
    s->status.activation_url[0] = 0;
    s->status.activation_code[0] = 0;
    s->status.activation_hint[0] = 0;
    xSemaphoreGive(s->mutex);
}

void xz_activation(claw_xiaozhi_handle_t s, const char *code, const char *url, const char *hint)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (!atomic_load(&s->ending)) {
        s->status.binding_session = true;
        strlcpy(s->status.activation_url, url ? url : "", sizeof(s->status.activation_url));
        strlcpy(s->status.state, "pairing", sizeof(s->status.state));
        strlcpy(s->status.activation_code, code, sizeof(s->status.activation_code));
        if (!hint || strlcpy(s->status.activation_hint, hint, sizeof(s->status.activation_hint)) >= sizeof(s->status.activation_hint)) {
            s->status.activation_hint[0] = 0;
        }
    }
    xSemaphoreGive(s->mutex);
}

static esp_err_t send_hello(xz_transport_t net, const xz_endpoint_t *ep)
{
    cJSON *json = cJSON_CreateObject();
    cJSON *audio = cJSON_AddObjectToObject(json, "audio_params");
    cJSON *features = cJSON_AddObjectToObject(json, "features");
    bool ok = cJSON_AddStringToObject(json, "type", "hello") &&
              cJSON_AddStringToObject(json, "transport", ep->mqtt ? "udp" : "websocket") &&
              cJSON_AddNumberToObject(json, "version", ep->mqtt ? 3 : ep->version) &&
              cJSON_AddBoolToObject(features, "mcp", true) &&
              (!ep->mqtt || cJSON_AddBoolToObject(features, "udp_probe", true)) &&
              cJSON_AddStringToObject(audio, "format", "opus") && cJSON_AddNumberToObject(audio, "channels", 1) &&
              cJSON_AddNumberToObject(audio, "sample_rate", XZ_INPUT_HZ) &&
              cJSON_AddNumberToObject(audio, "frame_duration", XZ_FRAME_MS);
    esp_err_t err = ok ? xz_transport_json(net, json) : ESP_ERR_NO_MEM;
    cJSON_Delete(json);
    return err;
}

static esp_err_t listen(conversation_t *c)
{
    cJSON *json = cJSON_CreateObject();
    bool ok = cJSON_AddStringToObject(json, "type", "listen") && cJSON_AddStringToObject(json, "session_id", c->session) &&
              cJSON_AddStringToObject(json, "state", "start") && cJSON_AddStringToObject(json, "mode", "auto");
    esp_err_t err = ok ? xz_transport_json(c->net, json) : ESP_ERR_NO_MEM;
    cJSON_Delete(json);
    if (err == ESP_OK) {
        err = xz_audio_clear_input(c->audio);
    }
    if (err == ESP_OK) {
        c->listening = true;
        c->awaiting_reply = false;
        xz_tools_on_listen(c->tools);
        xz_state(c->owner, "listening", ESP_OK);
    }
    return err;
}

static esp_err_t finish_playback(conversation_t *c)
{
    c->resume_at_us = 0;
    c->prefill_until_us = 0;
    esp_err_t err = xz_audio_drain(c->audio);
    return err == ESP_OK ? listen(c) : err;
}

static void pop_audio(conversation_t *c)
{
    free(c->play[c->head]);
    c->head = (c->head + 1) % XZ_PLAY_SLOTS;
    --c->queued;
}

static void queue_audio(conversation_t *c, xz_packet_t *packet, int64_t now)
{
    c->play[(c->head + c->queued) % XZ_PLAY_SLOTS] = packet;
    ++c->queued;
    if (!c->prefill_until_us) {
        c->prefill_until_us = now + XZ_PREFILL_MS * 1000;
    }
    if (c->resume_at_us) {
        // Count the UDP grace period from reception, overlapping playback.
        c->resume_at_us = now + XZ_UDP_TAIL_MS * 1000;
    }
}

static esp_err_t play_pending(conversation_t *c)
{
    if (!c->queued) {
        return ESP_OK;
    }
    int64_t now = esp_timer_get_time();
    if (c->udp_audio && !c->finished && !c->resume_at_us &&
            now < c->prefill_until_us && c->queued < XZ_PREFILL_FRAMES) {
        return ESP_OK;
    }
    c->prefill_until_us = now;
    // One frame per iteration. A full FIFO must free a slot before the
    // next poll. WebSocket audio remains ordered with its stop message.
    bool wait = !c->udp_audio || c->finished || c->queued == XZ_PLAY_SLOTS;
    xz_packet_t *pkt = c->play[c->head];
    esp_err_t err = xz_audio_play(c->audio, pkt->data, pkt->size, wait);
    if (!wait && err == ESP_ERR_NOT_FINISHED) {
        return ESP_OK;
    }
    if (err == ESP_OK) {
        pop_audio(c);
        xSemaphoreTake(c->owner->mutex, portMAX_DELAY);
        ++c->owner->status.played_frames;
        if (c->owner->chat) {
            c->owner->chat->waiting = false;
        }
        xSemaphoreGive(c->owner->mutex);
    }
    return err;
}

static esp_err_t received(conversation_t *c, const cJSON *msg)
{
    const char *type = xz_string(msg, "type");
    const char *session = xz_string(msg, "session_id");
    if (!type) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (c->joined && session && strcmp(session, c->session)) {
        return c->udp_audio ? xz_tools_discovery(c->owner, c->net, msg) : ESP_OK;
    }
    if (!strcmp(type, "hello")) {
        if (c->joined || !session || !session[0] || strlcpy(c->session, session, sizeof(c->session)) >= sizeof(c->session)) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        esp_err_t err = xz_transport_hello(c->net, msg);
        if (err == ESP_OK && !c->audio) {
            err = xz_audio_open(&c->audio);
        }
        if (err == ESP_OK) {
#if CONFIG_APP_XIAOZHI_EVAL
            xz_audio_set_eval(c->audio, &c->owner->eval);
#endif
            err = xz_audio_open_input(c->audio);
        }
        if (err != ESP_OK) {
            return err;
        }
        c->joined = true;
        return listen(c);
    }
    if (!strcmp(type, "mcp")) {
        const cJSON *rpc = cJSON_GetObjectItemCaseSensitive(msg, "payload");
        if (c->udp_audio && (!c->joined || !session)) {
            return xz_tools_discovery(c->owner, c->net, msg);
        }
        return xz_tools_message(c->tools, c->net, session ? session : c->session, rpc);
    }
    if (!c->joined) {
        return ESP_OK;
    }
    if (!strcmp(type, "goodbye")) {
        c->finished = true;
    } else if (!strcmp(type, "stt")) {
        const char *text = xz_string(msg, "text");
        if (text && *text) {
#if CONFIG_APP_XIAOZHI_EVAL
            esp_err_t err = xz_eval_stt(&c->owner->eval, text);
            if (err != ESP_OK) {
                return err;
            }
#endif
            c->awaiting_reply = true;
            xz_chat_begin(c->owner, xz_tools_hint_echo(c->tools, text) ? NULL : text);
        }
    } else if (!strcmp(type, "tts")) {
        const char *state = xz_string(msg, "state");
        if (state && !strcmp(state, "start")) {
            c->resume_at_us = 0;
            c->listening = false;
            xz_state(c->owner, "speaking", ESP_OK);
        } else if (state && !strcmp(state, "sentence_start")) {
            xz_chat_reply(c->owner, xz_string(msg, "text"));
        } else if (state && !strcmp(state, "stop") && !c->listening) {
#if CONFIG_APP_XIAOZHI_EVAL
            if (c->owner->eval.stt && !c->owner->eval.reply_us) {
                c->owner->eval.reply_us = esp_timer_get_time();
            }
#endif
            if (!c->udp_audio) {
                return finish_playback(c);
            }
            c->resume_at_us = esp_timer_get_time() + XZ_UDP_TAIL_MS * 1000;
        }
    }
    return ESP_OK;
}

static esp_err_t closed(claw_xiaozhi_handle_t s, const xz_packet_t *packet)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->running && packet->size) {
        strlcpy(s->status.transport_error, (const char *)packet->data, sizeof(s->status.transport_error));
    }
    xSemaphoreGive(s->mutex);
    return packet->error != ESP_OK ? packet->error : ESP_ERR_INVALID_STATE;
}

static esp_err_t run_conversation(conversation_t *c, const xz_endpoint_t *ep)
{
    esp_err_t err = xz_tools_open(c->owner, &c->tools);
    if (err != ESP_OK) {
        return err;
    }
    if (c->udp_audio) {
        xz_transport_begin_audio(c->net, c->owner->status.generation);
        err = send_hello(c->net, ep);
    } else {
        err = xz_transport_open(ep, NULL, &c->net);
    }
    int64_t started = esp_timer_get_time(), last_rx = started;
    uint32_t poll_ms = XZ_POLL_MS;
    while (err == ESP_OK && !atomic_load(&c->owner->ending) && !c->finished) {
        int64_t deadline = c->joined ? last_rx + XZ_IDLE_MS * 1000 : started + XZ_CONNECT_MS * 1000;
        if (esp_timer_get_time() > deadline) {
            return ESP_ERR_TIMEOUT;
        }
        xz_packet_t *packet = NULL;
        err = xz_transport_poll(c->net, &packet, poll_ms);
        // Poll once without waiting on MQTT after a datagram. Drain a burst
        // promptly, then return to a blocking poll when the socket is empty.
        poll_ms = packet && packet->type == XZ_AUDIO && c->udp_audio ? 0 : XZ_POLL_MS;
        if (atomic_load(&c->owner->ending)) {
            free(packet);
            break;
        }
        if (err == ESP_OK && packet) {
            last_rx = esp_timer_get_time();
            switch (packet->type) {
            case XZ_CONNECTED: err = c->udp_audio ? ESP_ERR_INVALID_STATE : send_hello(c->net, ep); break;
            case XZ_CLOSED: err = closed(c->owner, packet); break;
            case XZ_JSON: {
                cJSON *msg = cJSON_ParseWithLength((char *)packet->data, packet->size);
                if (c->udp_audio && packet->generation != c->owner->status.generation) {
                    err = xz_tools_discovery(c->owner, c->net, msg);
                } else {
                    err = received(c, msg);
                }
                cJSON_Delete(msg);
                break;
            }
            case XZ_AUDIO:
                if (c->audio && !c->listening) {
                    queue_audio(c, packet, last_rx);
                    packet = NULL;
                }
                break;
            }
        }
        free(packet);
#if CONFIG_APP_XIAOZHI_EVAL
        if (xz_eval_done(&c->owner->eval)) {
            break;
        }
#endif
        if (err == ESP_OK && !c->finished) {
            err = play_pending(c);
        }
        if (err == ESP_OK && !c->queued && c->resume_at_us && esp_timer_get_time() >= c->resume_at_us && !c->finished) {
            err = finish_playback(c);
        }
        if (err == ESP_OK && !c->finished) {
            err = xz_tools_poll(c->tools, c->net);
        }
        if (err == ESP_OK && c->listening && !c->finished && !atomic_load(&c->owner->ending)) {
            bool sent, quiet;
            err = xz_audio_capture(c->audio, c->net, &sent, &quiet);
            if (err == ESP_OK && quiet && !c->awaiting_reply) {
                xz_tools_on_quiet(c->tools, c->net, c->session);
            }
            if (sent) {
                xSemaphoreTake(c->owner->mutex, portMAX_DELAY);
                ++c->owner->status.sent_frames;
                xSemaphoreGive(c->owner->mutex);
            }
        }
    }
    return err;
}

static wifi_ps_type_t suspend_power_save(void)
{
    wifi_ps_type_t ps;
    if (esp_wifi_get_ps(&ps) == ESP_OK && ps != WIFI_PS_NONE && esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK) {
        return ps;
    }
    return WIFI_PS_NONE;
}

static void restore_power_save(wifi_ps_type_t saved)
{
    wifi_ps_type_t ps;
    if (saved != WIFI_PS_NONE && esp_wifi_get_ps(&ps) == ESP_OK &&
            ps == WIFI_PS_NONE && esp_wifi_set_ps(saved) != ESP_OK) {
        ESP_LOGW("xiaozhi", "Could not restore Wi-Fi power saving");
    }
}

bool xz_network_ready(void)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    return sta && esp_netif_is_netif_up(sta) && esp_netif_get_ip_info(sta, &info) == ESP_OK && info.ip.addr;
}

static void release_connection(claw_xiaozhi_handle_t s, connection_t *link)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    s->status.mqtt_connected = false;
    xSemaphoreGive(s->mutex);
    xz_transport_close(link->mqtt);
    free(link->ep);
    link->mqtt = NULL;
    link->ep = NULL;
}

static esp_err_t prepare_connection(claw_xiaozhi_handle_t s, connection_t *link, bool interactive, bool *binding_only)
{
    link->ep = calloc(1, sizeof(*link->ep));
    if (!link->ep) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = xz_bootstrap(s, link->ep, interactive);
    if (interactive) {
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        *binding_only = s->status.binding_session;
        xSemaphoreGive(s->mutex);
    }
    if (err != ESP_OK || *binding_only || !link->ep->mqtt) {
        // A WebSocket carries both control and audio and opens only on demand.
        return err;
    }
    if (atomic_load(&s->ending)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (interactive) {
        xz_state(s, "connecting", ESP_OK);
    }
    err = xz_transport_open(link->ep, s->wake, &link->mqtt);
    int64_t deadline = esp_timer_get_time() + XZ_CONNECT_MS * 1000;
    while (err == ESP_OK && !atomic_load(&s->ending) && esp_timer_get_time() < deadline) {
        xz_packet_t *p = NULL;
        err = xz_transport_poll(link->mqtt, &p, XZ_POLL_MS);
        if (p) {
            bool connected = p->type == XZ_CONNECTED && xz_transport_connected(link->mqtt);
            if (p->type == XZ_CLOSED) {
                err = closed(s, p);
            }
            free(p);
            if (connected) {
                xSemaphoreTake(s->mutex, portMAX_DELAY);
                s->status.mqtt_connected = true;
                xSemaphoreGive(s->mutex);
                return ESP_OK;
            }
        }
    }
    return err != ESP_OK ? err : ESP_ERR_TIMEOUT;
}

// The broker can request the tool list immediately after CONNECT, before any voice hello.
static bool poll_idle(claw_xiaozhi_handle_t s, connection_t *link)
{
    xz_packet_t *packet = NULL;
    esp_err_t err = xz_transport_poll(link->mqtt, &packet, 0);
    if (err == ESP_OK && !packet) {
        return false;
    }
    if (packet && packet->type == XZ_JSON) {
        cJSON *msg = cJSON_ParseWithLength((char *)packet->data, packet->size);
        err = msg ? xz_tools_discovery(s, link->mqtt, msg) : ESP_ERR_INVALID_RESPONSE;
        cJSON_Delete(msg);
    }
    free(packet);
    if (err != ESP_OK) {
        release_connection(s, link);
    }
    return true;
}

static esp_err_t converse(claw_xiaozhi_handle_t s, const connection_t *link, bool by_voice)
{
    conversation_t c = {.owner = s, .net = link->mqtt, .udp_audio = link->ep->mqtt};
#if CONFIG_APP_XIAOZHI_WAKE_WORD
    if (by_voice) {
        esp_err_t err = xz_audio_open(&c.audio);
        if (err == ESP_OK && !atomic_load(&s->ending)) {
            xz_state(s, "speaking", ESP_OK);
            xz_chat_reply(s, XZ_WAKE_REPLY_TEXT);
            err = xz_audio_wake_reply(c.audio, &s->ending);
        }
        if (err != ESP_OK || atomic_load(&s->ending)) {
            xz_audio_close(c.audio);
            return err;
        }
    }
#else
    (void)by_voice;
#endif
    xz_state(s, "connecting", ESP_OK);
    esp_err_t err = run_conversation(&c, link->ep);
    // A server goodbye may overtake queued audio. Explicit End and errors
    // discard the backlog immediately. No queued frame survives a session.
    while (c.queued && c.finished && err == ESP_OK && !atomic_load(&s->ending)) {
        err = play_pending(&c);
    }
    if (c.finished && c.audio && err == ESP_OK && !atomic_load(&s->ending)) {
        err = xz_audio_drain(c.audio);
    }
    while (c.queued) {
        pop_audio(&c);
    }
    xz_audio_close(c.audio);
    if (c.udp_audio) {
        xz_transport_end_audio(c.net);
        if (!c.joined && err == ESP_OK) {
            // Cancelled with a hello outstanding. Its reply must never join a later session.
            err = ESP_ERR_INVALID_STATE;
        }
        if (c.joined && !c.finished && xz_transport_connected(c.net)) {
            cJSON *bye = cJSON_CreateObject();
            bool ok = cJSON_AddStringToObject(bye, "type", "goodbye") &&
                      cJSON_AddStringToObject(bye, "session_id", c.session);
            esp_err_t sent = ok ? xz_transport_json(c.net, bye) : ESP_ERR_NO_MEM;
            if (err == ESP_OK) {
                err = sent;
            }
            cJSON_Delete(bye);
        }
    } else {
        xz_transport_close(c.net);
    }
    xz_tools_close(c.tools);
    return err;
}

static void finish_conversation(claw_xiaozhi_handle_t s, esp_err_t err)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
#if CONFIG_APP_XIAOZHI_EVAL
    free(s->eval.pcm);
    s->eval.pcm = NULL;
    s->eval.cancelled = atomic_load(&s->ending);
#endif
    if (atomic_load(&s->ending)) {
        s->status.binding_session = false;
        err = ESP_OK;
    }
    strlcpy(s->status.state, !s->enabled ? "stopping" : err == ESP_OK ? "ready" : "error", sizeof(s->status.state));
    s->status.error = err;
    if (err == ESP_OK) {
        s->status.transport_error[0] = 0;
    }
    s->status.activation_url[0] = 0;
    s->status.activation_code[0] = 0;
    s->status.activation_hint[0] = 0;
    s->running = false;
    atomic_store(&s->ending, !s->enabled);
    xSemaphoreGive(s->mutex);
    if (err != ESP_OK) {
        ESP_LOGW("xiaozhi", "Conversation ended: %s", esp_err_to_name(err));
    }
}

#if CONFIG_APP_XIAOZHI_WAKE_WORD
#define XZ_WAKE_RETRY_US (10 * 1000 * 1000)
#define XZ_WAKE_REARM_US (500 * 1000)

typedef struct {
    xz_wake_t detector;
    uint32_t revision;
    int64_t retry_at;
} wake_monitor_t;

static esp_err_t start_locked(claw_xiaozhi_handle_t s, uint32_t *owned_generation);

// Only the worker opens or closes SYSTEM input. No model or audio call holds
// the admission mutex. A concurrent manual start or settings change wins.
static bool monitor_wake(claw_xiaozhi_handle_t s, wake_monitor_t *m, bool available)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    uint32_t revision = s->wake_revision;
    bool wanted = available && s->enabled && !s->running && !s->status.binding_session && !strcmp(s->settings.xiaozhi_wake_enabled, "true");
    xSemaphoreGive(s->mutex);
    if (!wanted && !m->detector && !m->retry_at && revision == m->revision) {
        return false;
    }
    if (!wanted || revision != m->revision) {
        xz_wake_close(m->detector);
        *m = (wake_monitor_t) {
            .revision = revision
        };
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        s->status.wake_active = false;
        s->status.wake_error = ESP_OK;
        xSemaphoreGive(s->mutex);
        if (!wanted) {
            return false;
        }
    }
    if (esp_timer_get_time() < m->retry_at) {
        return false;
    }
    bool opening = !m->detector, detected = false;
    esp_err_t err = opening ? xz_wake_open(s->wake, &m->detector) : ESP_OK;
    if (err == ESP_OK) {
        err = xz_wake_poll(m->detector, &detected);
    }
    if (!opening && !detected && err == ESP_OK) {
        return false;
    }
    if (detected || err != ESP_OK) {
        xz_wake_close(m->detector);
        m->detector = NULL;
    }
    if (err != ESP_OK) {
        ESP_LOGW("xiaozhi", "Wake detector: %s", esp_err_to_name(err));
        m->retry_at = esp_timer_get_time() + XZ_WAKE_RETRY_US;
    }
    // The idle IP check is rate-limited. Confirm connectivity before admission.
    detected = detected && xz_network_ready();
    uint32_t created = 0;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->enabled && !s->running && s->wake_revision == revision) {
        s->status.wake_active = m->detector != NULL;
        s->status.wake_error = err;
        if (err == ESP_OK && detected) {
            s->status.wake_error = start_locked(s, &created);
        }
    }
    xSemaphoreGive(s->mutex);
    if (created && s->on_wake) {
        s->on_wake(s->wake_ctx, created);
    }
    return created != 0;
}
#endif

static void worker(void *ctx)
{
    claw_xiaozhi_handle_t s = ctx;
    connection_t link = {0};
#if CONFIG_APP_XIAOZHI_WAKE_WORD
    wake_monitor_t monitor = {0};
    int64_t next_ip_check = 0;
#endif
    int64_t retry_at = 0;
    uint32_t backoff = XZ_RETRY_FIRST_MS;
    for (;;) {
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        bool enabled = s->enabled, requested = s->running;
        bool binding_only = requested && s->status.binding_session;
        xSemaphoreGive(s->mutex);
        if (!enabled) {
            break;
        }
        bool online;
#if CONFIG_APP_XIAOZHI_WAKE_WORD
        // Microphone notifications can arrive every 20 ms. Keep IP checks
        // at the normal idle cadence while the detector is running.
        int64_t now = esp_timer_get_time();
        online = monitor.detector && !requested && now < next_ip_check;
        if (!online) {
            online = xz_network_ready();
            next_ip_check = now + XZ_IDLE_POLL_MS * 1000;
        }
#else
        online = xz_network_ready();
#endif
        bool disconnected = link.ep && (!online || (link.mqtt && !xz_transport_connected(link.mqtt)));
        bool by_voice = false;
#if CONFIG_APP_XIAOZHI_WAKE_WORD
        // An endpoint exists only after discovery and any required pairing.
        // Release input before a manual start or a blocking disconnect.
        by_voice = monitor_wake(s, &monitor, link.ep && !disconnected && !requested);
        requested |= by_voice;
#endif
        if (disconnected) {
            release_connection(s, &link);
        }
        if (requested && atomic_load(&s->ending)) {
            finish_conversation(s, ESP_OK);
            continue;
        }
        if (!requested && link.mqtt && poll_idle(s, &link)) {
            continue;
        }
        if (!requested && (!online || link.ep || esp_timer_get_time() < retry_at)) {
            xSemaphoreTake(s->wake, pdMS_TO_TICKS(XZ_IDLE_POLL_MS));
            continue;
        }
        if (requested && !link.ep) {
            xz_state(s, "provisioning", ESP_OK);
        }
        // Keep low-power idle. Discovery, handshake and audio benefit from prompt Wi-Fi delivery.
        wifi_ps_type_t ps = suspend_power_save();
        esp_err_t err = link.ep ? ESP_OK : prepare_connection(s, &link, requested, &binding_only);
        if (err == ESP_OK && binding_only) {
            // Discovery confirmed the binding. Idle discovery can reconnect for tools;
            // audio and wake detection wait for the next explicit conversation.
            release_connection(s, &link);
        } else if (err == ESP_OK && requested && !atomic_load(&s->ending)) {
            err = converse(s, &link, by_voice);
        }
        restore_power_save(ps);
        if (err != ESP_OK) {
            release_connection(s, &link);
            retry_at = err == ESP_ERR_NOT_FINISHED ? INT64_MAX : esp_timer_get_time() + backoff * 1000;
            backoff = backoff * 2 < XZ_RETRY_MAX_MS ? backoff * 2 : XZ_RETRY_MAX_MS;
        } else {
            retry_at = 0;
            backoff = XZ_RETRY_FIRST_MS;
        }
        if (requested) {
            finish_conversation(s, err);
#if CONFIG_APP_XIAOZHI_WAKE_WORD
            monitor.retry_at = esp_timer_get_time() + XZ_WAKE_REARM_US;
#endif
        }
        // A concurrent start during idle discovery is served on the next pass.
    }
#if CONFIG_APP_XIAOZHI_WAKE_WORD
    xz_wake_close(monitor.detector);
#endif
    release_connection(s, &link);
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    s->status.wake_active = false;
    s->status.wake_error = ESP_OK;
    s->worker_live = s->running = false;
#if CONFIG_APP_XIAOZHI_EVAL
    xz_eval_clear(&s->eval);
#endif
    s->status.binding_session = false;
    s->status.activation_url[0] = 0;
    s->status.activation_code[0] = 0;
    s->status.activation_hint[0] = 0;
    xSemaphoreGive(s->done);
    xSemaphoreGive(s->mutex);
    claw_task_delete(NULL);
}

esp_err_t claw_xiaozhi_create(const claw_xiaozhi_config_t *cfg, claw_xiaozhi_handle_t *out)
{
    if (!cfg || !cfg->router || !cfg->channel.publish || !cfg->channel.cancel || !cfg->channel.enable ||
            !cfg->channel.is_command || !cfg->channel.sessions ||
            !cfg->board || strlen(cfg->board) >= sizeof(((claw_xiaozhi_handle_t)0)->board) || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
#if !defined(CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM) || !defined(CONFIG_SPI_FLASH_AUTO_SUSPEND)
    if (cfg->worker_stack_in_psram) {
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif
    claw_xiaozhi_handle_t s = calloc(1, sizeof(*s));
    if (!s) {
        return ESP_ERR_NO_MEM;
    }
    s->mutex = xSemaphoreCreateMutex();
    s->done = xSemaphoreCreateBinary();
    s->wake = xSemaphoreCreateBinary();
    esp_err_t err = s->mutex && s->done && s->wake ? claw_service_ref_create(&s->ref) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        s->router = cfg->router;
        s->channel = cfg->channel;
        s->apps = cfg->apps;
        s->apps_ctx = cfg->apps_ctx;
        s->worker_stack_in_psram = cfg->worker_stack_in_psram;
        s->on_wake = cfg->on_wake;
        s->wake_ctx = cfg->wake_ctx;
        strcpy(s->board, cfg->board);
        strcpy(s->status.state, "disabled");
    }
    if (err != ESP_OK) {
        if (s->ref) {
            claw_service_ref_delete(s->ref);
        }
        if (s->mutex) {
            vSemaphoreDelete(s->mutex);
        }
        if (s->done) {
            vSemaphoreDelete(s->done);
        }
        if (s->wake) {
            vSemaphoreDelete(s->wake);
        }
        free(s);
    } else {
        *out = s;
    }
    return err;
}

claw_service_ref_handle_t claw_xiaozhi_get_ref(claw_xiaozhi_handle_t s)
{
    return s ? s->ref : NULL;
}

esp_err_t claw_xiaozhi_status(claw_xiaozhi_handle_t s, claw_xiaozhi_status_t *out)
{
    if (!s || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    *out = s->status;
    xSemaphoreGive(s->mutex);
    return ESP_OK;
}

esp_err_t claw_xiaozhi_start_conversation(claw_xiaozhi_handle_t s)
{
    return xz_start(s, NULL);
}

static esp_err_t start_locked(claw_xiaozhi_handle_t s, uint32_t *owned_generation)
{
#if CONFIG_APP_XIAOZHI_EVAL
    if (!s->eval.pcm) {
        return ESP_ERR_INVALID_STATE;
    }
#endif
    esp_err_t err = ESP_OK;
    if (!s->enabled || s->draining || (s->running && atomic_load(&s->ending))) {
        err = ESP_ERR_INVALID_STATE;
    } else if (!s->running) {
        s->running = true;
        atomic_store(&s->ending, false);
        s->status = (claw_xiaozhi_status_t) {
            // A retry can discover the account already bound after a local timeout.
            .binding_session = s->status.binding_session && s->status.error != ESP_OK,
            .generation = s->status.generation + 1,
            .mqtt_connected = s->status.mqtt_connected
        };
        if (!s->status.generation) {
            ++s->status.generation;
        }
        if (s->chat) {
            memset(s->chat, 0, sizeof(*s->chat));
        } else {
            // Subtitles are optional for headless callers. Report allocation failure to readers.
            s->chat = heap_caps_calloc(1, sizeof(*s->chat), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        strcpy(s->status.state, s->status.mqtt_connected ? "connecting" : "provisioning");
        if (owned_generation) {
            *owned_generation = s->status.generation;
        }
        xSemaphoreGive(s->wake);
    }
    return err;
}

#if CONFIG_APP_XIAOZHI_EVAL
esp_err_t claw_xiaozhi_eval(claw_xiaozhi_handle_t s, char **pcm, size_t bytes, cJSON *out)
{
    if (!s || !out || (pcm && (!*pcm || !bytes || bytes % sizeof(int16_t)))) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (pcm) {
        if (!s->enabled || s->draining || s->running) {
            err = ESP_ERR_INVALID_STATE;
        } else {
            cJSON *calls = cJSON_CreateArray();
            if (!calls) {
                err = ESP_ERR_NO_MEM;
            } else {
                xz_eval_clear(&s->eval);
                s->eval = (xz_eval_t) {
                    .pcm = *pcm, .bytes = bytes, .calls = calls
                };
                *pcm = NULL;
                err = start_locked(s, NULL);
                if (err != ESP_OK) {
                    xz_eval_clear(&s->eval);
                }
            }
        }
    }
    if (err == ESP_OK && (!cJSON_AddNumberToObject(out, "generation", s->status.generation) ||
                          !cJSON_AddBoolToObject(out, "running", s->running) ||
                          !cJSON_AddStringToObject(out, "state", s->status.state) ||
                          !cJSON_AddStringToObject(out, "error", esp_err_to_name(s->status.error)) ||
                          !cJSON_AddNumberToObject(out, "sent_frames", s->status.sent_frames))) {
        err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK && !s->running && s->eval.calls) {
        err = xz_eval_snapshot(&s->eval, out);
    }
    xSemaphoreGive(s->mutex);
    return err;
}
#endif

esp_err_t xz_start(claw_xiaozhi_handle_t s, uint32_t *owned_generation)
{
    if (!s) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    esp_err_t err = start_locked(s, owned_generation);
    xSemaphoreGive(s->mutex);
    return err;
}

esp_err_t claw_xiaozhi_try_open(claw_xiaozhi_handle_t s, uint32_t *generation, bool *owned)
{
    if (!s || !generation || !owned) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!xSemaphoreTake(s->mutex, 0)) {
        return ESP_ERR_NOT_FINISHED;
    }
    uint32_t created = 0;
    esp_err_t err = start_locked(s, &created);
    if (err == ESP_OK) {
        *generation = s->status.generation;
        *owned = created != 0;
    } else if (!s->enabled) {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreGive(s->mutex);
    return err;
}

esp_err_t claw_xiaozhi_end_conversation(claw_xiaozhi_handle_t s)
{
    return xz_end(s, 0);
}

static esp_err_t end_conversation(claw_xiaozhi_handle_t s, uint32_t generation, TickType_t wait)
{
    if (!s) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!xSemaphoreTake(s->mutex, wait)) {
        return ESP_ERR_NOT_FINISHED;
    }
    if (generation && s->status.generation != generation) {
        xSemaphoreGive(s->mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (s->running) {
        atomic_store(&s->ending, true);
        strcpy(s->status.state, "stopping");
    }
    xSemaphoreGive(s->mutex);
    return ESP_OK;
}

esp_err_t xz_end(claw_xiaozhi_handle_t s, uint32_t generation)
{
    return end_conversation(s, generation, portMAX_DELAY);
}

esp_err_t claw_xiaozhi_try_end(claw_xiaozhi_handle_t s, uint32_t generation)
{
    return generation ? end_conversation(s, generation, 0) : ESP_ERR_INVALID_ARG;
}

esp_err_t claw_xiaozhi_stop(claw_xiaozhi_handle_t s, uint32_t ms)
{
    if (!s) {
        return ESP_ERR_INVALID_ARG;
    }
    int64_t deadline = esp_timer_get_time() + (int64_t)ms * 1000;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    s->enabled = false;
    s->draining = true;
    xz_tasks_cancel_locked(s);
    atomic_store(&s->ending, true);
    bool live = s->worker_live;
    strcpy(s->status.state, live ? "stopping" : "disabled");
    xSemaphoreGive(s->wake);
    xSemaphoreGive(s->mutex);
    esp_err_t err = s->channel.enable(s->channel.ctx, false);
    if (err != ESP_OK) {
        return err;
    }
    err = claw_service_ref_quiesce(s->ref, ms);
    if (err != ESP_OK) {
        return err;
    }
    int64_t remain = deadline - esp_timer_get_time();
    if (live && !xSemaphoreTake(s->done, pdMS_TO_TICKS(remain > 0 ? (uint32_t)((remain + 999) / 1000) : 0))) {
        return ESP_ERR_TIMEOUT;
    }
    err = xz_tasks_stop(s, deadline);
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    s->draining = false;
    free(s->chat);
    s->chat = NULL;
    strcpy(s->status.state, "disabled");
    s->status.error = ESP_OK;
    s->status.transport_error[0] = 0;
    xSemaphoreGive(s->mutex);
    return claw_service_ref_set(s->ref, NULL);
}

esp_err_t claw_xiaozhi_apply_settings(claw_xiaozhi_handle_t s, const xiaozhi_settings_t *settings)
{
    if (!s || !settings) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = settings_schema_validate(&xiaozhi_settings_schema, settings, NULL);
    if (err != ESP_OK) {
        return err;
    }
    bool enable = !strcmp(settings->xiaozhi_enabled, "true");
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    bool same = !s->draining && s->enabled == enable && !strcmp(s->settings.xiaozhi_ota_url, settings->xiaozhi_ota_url);
    if (same && strcmp(s->settings.xiaozhi_wake_enabled, settings->xiaozhi_wake_enabled)) {
        // Discovery borrows the URL. Leave it, the conversation and detached jobs intact.
        strcpy(s->settings.xiaozhi_wake_enabled, settings->xiaozhi_wake_enabled);
        ++s->wake_revision;
        xSemaphoreGive(s->wake);
    }
    xSemaphoreGive(s->mutex);
    if (same) {
        return ESP_OK;
    }
    err = claw_xiaozhi_stop(s, XZ_DRAIN_MS);
    if (err != ESP_OK) {
        return err;
    }
    if (enable) {
        err = s->channel.enable(s->channel.ctx, true);
        if (err != ESP_OK) {
            return err;
        }
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    s->settings = *settings;
    if (enable) {
        atomic_store(&s->ending, false);
        xSemaphoreTake(s->done, 0);
        xSemaphoreTake(s->wake, 0);
        const claw_task_config_t task = {
            .name = "xiaozhi", .stack_size = XZ_STACK_BYTES, .priority = 5, .core_id = AUDIO_HUB_TASK_CORE,
            .stack_policy = s->worker_stack_in_psram ? CLAW_TASK_STACK_PSRAM_ONLY : CLAW_TASK_STACK_INTERNAL_ONLY
        };
        if (claw_task_create(&task, worker, s, NULL) != pdPASS) {
            err = s->status.error = ESP_ERR_NO_MEM;
        } else {
            s->worker_live = s->enabled = true;
            strcpy(s->status.state, "ready");
        }
    }
    xSemaphoreGive(s->mutex);
    if (err != ESP_OK) {
        esp_err_t cleanup = s->channel.enable(s->channel.ctx, false);
        return cleanup == ESP_OK ? err : cleanup;
    }
    return claw_service_ref_set(s->ref, enable ? s : NULL);
}

esp_err_t claw_xiaozhi_delete(claw_xiaozhi_handle_t s)
{
    if (!s) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    bool busy = s->worker_live || s->enabled || s->draining;
    xSemaphoreGive(s->mutex);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = claw_service_ref_delete(s->ref);
    if (err != ESP_OK) {
        return err;
    }
    vSemaphoreDelete(s->done);
    vSemaphoreDelete(s->wake);
    vSemaphoreDelete(s->mutex);
#if CONFIG_APP_XIAOZHI_EVAL
    xz_eval_clear(&s->eval);
#endif
    free(s);
    return ESP_OK;
}

bool claw_xiaozhi_note_app_opened(claw_xiaozhi_handle_t s, uint32_t generation, const char *id)
{
    if (!s || !id || !*id || strlen(id) >= sizeof(s->status.last_opened_app)) {
        return false;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    bool current = s->enabled && s->running && !atomic_load(&s->ending) && generation == s->status.generation;
    if (current) {
        strlcpy(s->status.last_opened_app, id, sizeof(s->status.last_opened_app));
    }
    xSemaphoreGive(s->mutex);
    return current;
}
