/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <stdlib.h>
#include "esp_netif.h"
#include "esp_timer.h"
#include "xiaozhi_internal.h"

// Exercise the production worker against an MQTT handshake and a single
// system microphone slot. Only the test events cross into the worker.
enum { NONE, WORD, MANUAL_AND_WORD };
struct xz_wake {
    bool open;
};
struct xz_audio {
    bool open, input_open, flushed;
};
static struct {
    claw_xiaozhi_handle_t owner;
    xz_transport_t net;
    struct xz_wake wake;
    struct xz_audio audio;
    bool connect;
    uint32_t hello;
    unsigned replies, notices, handshakes;
    uint32_t presented;
    atomic_int event;
    atomic_bool hold_reply, binding_required, binding_timeout;
} device;

int esp_netif_is_netif_up(esp_netif_t *sta)
{
    return sta != NULL;
}

int esp_wifi_get_ps(wifi_ps_type_t *ps)
{
    *ps = WIFI_PS_NONE;
    return ESP_OK;
}

int esp_wifi_set_ps(wifi_ps_type_t ps)
{
    assert(ps == WIFI_PS_NONE);
    return ESP_OK;
}

esp_err_t xz_bootstrap(claw_xiaozhi_handle_t s, xz_endpoint_t *ep, bool interactive)
{
    if (atomic_load(&device.binding_required)) {
        if (!interactive) {
            return ESP_ERR_NOT_FINISHED;
        }
        xz_activation(s, "012345", "https://voice.example/console", "Sign in");
        atomic_store(&device.binding_required, false);
        if (atomic_exchange(&device.binding_timeout, false)) {
            return ESP_ERR_TIMEOUT;
        }
    }
    assert(s == device.owner && !device.wake.open);
    ep->mqtt = true;
    return ESP_OK;
}

esp_err_t xz_transport_open(const xz_endpoint_t *ep, SemaphoreHandle_t ready, xz_transport_t *net)
{
    assert(ep->mqtt && ready);
    device.connect = true;
    *net = device.net;
    return ESP_OK;
}

bool xz_transport_connected(xz_transport_t net)
{
    return net == device.net;
}

void xz_transport_close(xz_transport_t net)
{
    assert(!net || net == device.net);
}

void xz_transport_end_audio(xz_transport_t net)
{
    assert(net == device.net && !device.audio.open);
}

void xz_transport_begin_audio(xz_transport_t net, uint32_t generation)
{
    assert(net == device.net && !device.wake.open && generation);
    if (generation == device.presented) {
        assert(device.replies == device.notices && device.audio.open && !device.audio.input_open);
    } else {
        assert(!device.audio.open);
    }
    ++device.handshakes;
    device.hello = generation;
}

esp_err_t xz_transport_hello(xz_transport_t net, const cJSON *hello)
{
    assert(net == device.net && xz_string(hello, "session_id"));
    return ESP_OK;
}

esp_err_t xz_transport_poll(xz_transport_t net, xz_packet_t **out, uint32_t ms)
{
    assert(net == device.net);
    *out = NULL;
    if (!device.connect && !device.hello) {
        if (ms) {
            vTaskDelay(pdMS_TO_TICKS(ms));
        }
        return ESP_OK;
    }
    static const char hello[] = "{\"type\":\"hello\",\"session_id\":\"test\"}";
    xz_packet_t *p = calloc(1, sizeof(*p) + sizeof(hello));
    assert(p);
    if (device.connect) {
        p->type = XZ_CONNECTED;
        device.connect = false;
    } else {
        p->type = XZ_JSON;
        p->generation = device.hello;
        device.hello = 0;
        memcpy(p->data, hello, sizeof(hello));
        p->size = sizeof(hello) - 1;
    }
    *out = p;
    return ESP_OK;
}

esp_err_t xz_wake_open(SemaphoreHandle_t ready, xz_wake_t *out)
{
    assert(ready && !device.wake.open && !device.audio.open);
    device.wake.open = true;
    *out = &device.wake;
    return ESP_OK;
}

esp_err_t xz_wake_poll(xz_wake_t w, bool *detected)
{
    assert(w->open);
    int event = atomic_exchange(&device.event, NONE);
    if (event == MANUAL_AND_WORD) {
        // A manual request arrives during inference, before wake admission.
        assert(claw_xiaozhi_start_conversation(device.owner) == ESP_OK);
    }
    *detected = event != NONE;
    return ESP_OK;
}

void xz_wake_close(xz_wake_t w)
{
    if (w) {
        assert(w->open);
        w->open = false;
    }
}

esp_err_t xz_audio_open(xz_audio_t *out)
{
    assert(!device.wake.open && !device.audio.open);
    device.audio = (struct xz_audio) {
        .open = true
    };
    *out = &device.audio;
    return ESP_OK;
}

esp_err_t xz_audio_open_input(xz_audio_t a)
{
    assert(a->open && !a->input_open && !device.wake.open);
    a->input_open = true;
    return ESP_OK;
}

void xz_audio_close(xz_audio_t a)
{
    if (a) {
        a->open = false;
    }
}

esp_err_t xz_audio_drain(xz_audio_t a)
{
    assert(a->open);
    return ESP_OK;
}

esp_err_t xz_audio_clear_input(xz_audio_t a)
{
    assert(a->input_open);
    a->flushed = true;
    return ESP_OK;
}

esp_err_t xz_audio_wake_reply(xz_audio_t a, const atomic_bool *ending)
{
    claw_xiaozhi_status_t status;
    assert(claw_xiaozhi_status(device.owner, &status) == ESP_OK);
    assert(status.generation == device.presented && a->open && !a->input_open && !status.sent_frames);
    ++device.replies;
    while (atomic_load(&device.hold_reply) && !atomic_load(ending)) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return ESP_OK;
}

esp_err_t xz_audio_play(xz_audio_t a, uint8_t *data, size_t bytes, bool wait)
{
    (void)wait;
    assert(a->open && data && bytes);
    return ESP_OK;
}

esp_err_t xz_audio_capture(xz_audio_t a, xz_transport_t net, bool *sent, bool *quiet)
{
    assert(a->open && a->flushed && net == device.net);
    *sent = *quiet = false;
    return ESP_OK;
}

static void on_wake(void *ctx, uint32_t generation)
{
    claw_xiaozhi_status_t status;
    assert(claw_xiaozhi_status(ctx, &status) == ESP_OK && status.generation == generation);
    assert(!device.wake.open && !status.wake_active);
    device.presented = generation;
    ++device.notices;
}

static uint32_t wait_state(claw_xiaozhi_handle_t s, const char *state, bool armed)
{
    int64_t deadline = esp_timer_get_time() + 5 * 1000 * 1000;
    for (;;) {
        claw_xiaozhi_update_t view;
        esp_err_t err = claw_xiaozhi_try_peek(s, &view);
        assert(err == ESP_OK || err == ESP_ERR_NOT_FINISHED);
        if (err == ESP_OK && !strcmp(view.status.state, state) && view.status.wake_active == armed) {
            return view.status.generation;
        }
        assert(esp_timer_get_time() < deadline);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void test_voice_worker(claw_xiaozhi_handle_t s, xz_transport_t net)
{
    device.owner = s;
    device.net = net;
    s->on_wake = on_wake;
    s->wake_ctx = s;
    xiaozhi_settings_t cfg = {
        .xiaozhi_enabled = "true", .xiaozhi_ota_url = "https://test.invalid/"
    };
    const settings_field_t *wake = settings_schema_find(&xiaozhi_settings_schema, "xiaozhi_wake_enabled");
    assert(wake && !strcmp(wake->fallback, "true"));
    strlcpy(cfg.xiaozhi_wake_enabled, wake->fallback, sizeof(cfg.xiaozhi_wake_enabled));
    assert(claw_xiaozhi_apply_settings(s, &cfg) == ESP_OK);
    uint32_t initial = wait_state(s, "ready", true);
    device.event = MANUAL_AND_WORD;
    xSemaphoreGive(s->wake);
    assert(wait_state(s, "listening", false) == initial + 1);
    assert(!device.replies && !device.notices);
    assert(claw_xiaozhi_end_conversation(s) == ESP_OK);
    wait_state(s, "ready", true);

    device.event = WORD;
    xSemaphoreGive(s->wake);
    uint32_t generation = wait_state(s, "listening", false);
    assert(generation == initial + 2 && device.presented == generation);
    assert(device.replies == 1 && device.notices == 1);
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    assert(s->chat && s->chat->latest == 1 && !*s->chat->turns[0].user);
    assert(!strcmp(s->chat->turns[0].reply, "我在"));
    xSemaphoreGive(s->mutex);
    strcpy(cfg.xiaozhi_wake_enabled, "false");
    assert(claw_xiaozhi_apply_settings(s, &cfg) == ESP_OK);
    assert(wait_state(s, "listening", false) == generation);
    assert(claw_xiaozhi_end_conversation(s) == ESP_OK);
    wait_state(s, "ready", false);
    strcpy(cfg.xiaozhi_wake_enabled, "true");
    assert(claw_xiaozhi_apply_settings(s, &cfg) == ESP_OK);
    wait_state(s, "ready", true);

    // Ending during the local reply must release audio without starting a handshake.
    device.hold_reply = true;
    device.event = WORD;
    xSemaphoreGive(s->wake);
    assert(wait_state(s, "speaking", false) == generation + 1);
    assert(claw_xiaozhi_end_conversation(s) == ESP_OK);
    wait_state(s, "ready", true);
    assert(device.handshakes == 2 && !device.audio.open);

    device.hold_reply = false;
    device.event = WORD;
    xSemaphoreGive(s->wake);
    assert(wait_state(s, "listening", false) == generation + 2);
    assert(device.replies == 3 && device.handshakes == 3);
    assert(claw_xiaozhi_stop(s, 5000) == ESP_OK);
    assert(!device.audio.open && !device.wake.open);

    // First-time binding must finish before any audio handshake, even with wake enabled.
    device.binding_required = true;
    unsigned handshakes = device.handshakes;
    assert(claw_xiaozhi_apply_settings(s, &cfg) == ESP_OK);
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK);
    wait_state(s, "ready", false);
    claw_xiaozhi_status_t bound;
    assert(claw_xiaozhi_status(s, &bound) == ESP_OK && bound.binding_session && !bound.activation_code[0]);
    assert(device.handshakes == handshakes && !device.audio.open && !device.wake.open);
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK);
    assert(wait_state(s, "listening", false) == bound.generation + 1);
    assert(claw_xiaozhi_stop(s, 5000) == ESP_OK);

    // The phone can complete binding between a local timeout and the next code request.
    device.binding_required = device.binding_timeout = true;
    handshakes = device.handshakes;
    assert(claw_xiaozhi_apply_settings(s, &cfg) == ESP_OK);
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK);
    wait_state(s, "error", false);
    assert(claw_xiaozhi_start_conversation(s) == ESP_OK);
    wait_state(s, "ready", false);
    assert(claw_xiaozhi_status(s, &bound) == ESP_OK && bound.binding_session);
    assert(device.handshakes == handshakes && !device.audio.open && !device.wake.open);
    assert(claw_xiaozhi_stop(s, 5000) == ESP_OK);
}
