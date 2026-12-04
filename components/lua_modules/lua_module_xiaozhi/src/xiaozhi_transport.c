/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "mqtt_client.h"
#include "freertos/queue.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "psa/crypto.h"

#define RX_DEPTH 24
#define UDP_HEADER 16
#define UDP_TX_RETRY_TICKS 1
#define UDP_PROBE_TAG 16
#define UDP_PROBE_ALG PSA_ALG_TRUNCATED_MAC(PSA_ALG_HMAC(PSA_ALG_SHA_256), UDP_PROBE_TAG)
#define UDP_PING 2
#define UDP_PONG 3
#define UDP_PROBE_INTERVAL_US 15000000
#define UDP_PROBE_TIMEOUT_US 5000000
#define WS_TEXT 1
#define WS_BINARY 2
#define WS_CLOSE 8
#define WS_V2_HEADER 16
#define WS_V3_HEADER 4

struct xz_transport {
    const xz_endpoint_t *ep;
    esp_websocket_client_handle_t ws;
    esp_mqtt_client_handle_t mqtt;
    bool started;
    QueueHandle_t rx;
    SemaphoreHandle_t wake; // Borrowed until all transport callbacks have stopped.
    atomic_bool overflow, connected;
    atomic_uint generation; // Zero permits only MCP discovery while idle.
    // Only the single IDF transport callback producer accesses the fragment assembler.
    xz_packet_t *partial;
    size_t previous_frames;
    int udp;
    psa_key_id_t key;
    uint8_t nonce[UDP_HEADER];
    uint32_t tx_seq, rx_seq;
    // The voice worker owns the socket and one independent MQTT/UDP probe round.
    psa_key_id_t probe_key;
    uint8_t ping[UDP_HEADER + UDP_PROBE_TAG];
    uint32_t probe_seq;
    unsigned attempts;
    int64_t next_probe_us, probe_start_us;
    uint8_t wire[UDP_HEADER + XZ_OPUS_BYTES + 1];
};

static uint16_t read16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}
static uint32_t read32(const uint8_t *p)
{
    return ((uint32_t)read16(p) << 16) | read16(p + 2);
}
static void put16(uint8_t *p, unsigned n)
{
    p[0] = n >> 8;
    p[1] = n;
}
static void put32(uint8_t *p, uint32_t n)
{
    put16(p, n >> 16);
    put16(p + 2, n);
}

static void post_packet(xz_transport_t t, xz_packet_t *p)
{
    if (!p || !xQueueSend(t->rx, &p, 0)) {
        free(p);
        atomic_store(&t->overflow, true);
    }
    if (t->wake && !atomic_load(&t->generation)) {
        xSemaphoreGive(t->wake);
    }
}

static void notify(xz_transport_t t, xz_packet_type_t type)
{
    xz_packet_t *p = calloc(1, sizeof(*p));
    if (p) {
        p->type = type;
    }
    post_packet(t, p);
}

static xz_packet_t *failure_packet(esp_err_t error, const char *detail)
{
    ESP_LOGW("xiaozhi", "%s", detail);
    size_t n = strlen(detail);
    xz_packet_t *p = malloc(sizeof(*p) + n + 1);
    if (p) {
        p->type = XZ_CLOSED;
        p->size = n;
        p->error = error;
        memcpy(p->data, detail, n + 1);
    }
    return p;
}

static void transport_error(xz_transport_t t, const char *protocol, int kind, esp_err_t tls_error,
                            int tls_stack, int verify, int socket_error, int response)
{
    char detail[sizeof(((claw_xiaozhi_status_t *)0)->transport_error)];
    snprintf(detail, sizeof(detail), "%s type=%d tls=0x%x stack=%d verify=0x%x errno=%d response=%d",
             protocol, kind, (unsigned)tls_error, tls_stack, (unsigned)verify, socket_error, response);
    esp_err_t err = tls_error;
    if (err == ESP_OK) {
        err = response ? ESP_ERR_INVALID_RESPONSE : ESP_FAIL;
        if (socket_error == ETIMEDOUT) {
            err = ESP_ERR_TIMEOUT;
        }
    }
    post_packet(t, failure_packet(err, detail));
}

static void fragment(xz_transport_t t, int opcode, const char *bytes, int count, int offset, int total,
                     bool final, uint32_t generation)
{
    if (count < 0 || offset < 0 || total < 0 || total > XZ_WIRE_LIMIT || offset > total || count > total - offset) {
        atomic_store(&t->overflow, true);
        return;
    }
    if (!offset) {
        if (opcode) {
            free(t->partial);
            t->partial = NULL;
            t->previous_frames = 0;
        } else if (!t->partial) {
            atomic_store(&t->overflow, true);
            return;
        }
        size_t full = t->previous_frames + (size_t)total;
        if (full > XZ_WIRE_LIMIT) {
            atomic_store(&t->overflow, true);
            return;
        }
        xz_packet_t *p = realloc(t->partial, sizeof(*p) + full + 1);
        if (!p) {
            atomic_store(&t->overflow, true);
            return;
        }
        t->partial = p;
        if (opcode) {
            p->type = opcode == WS_BINARY ? XZ_AUDIO : XZ_JSON;
            p->generation = generation;
        }
        p->size = full;
    }
    xz_packet_t *p = t->partial;
    if (!p || t->previous_frames + offset + count > p->size) {
        atomic_store(&t->overflow, true);
        return;
    }
    if (count) {
        memcpy(p->data + t->previous_frames + offset, bytes, count);
    }
    if (offset + count == total) {
        t->previous_frames = p->size;
        if (final) {
            p->data[p->size] = 0;
            t->partial = NULL;
            t->previous_frames = 0;
            post_packet(t, p);
        }
    }
}

static void on_ws(void *arg, esp_event_base_t base, int32_t event, void *data)
{
    xz_transport_t t = arg;
    esp_websocket_event_data_t *e = data;
    if (event == WEBSOCKET_EVENT_CONNECTED) {
        notify(t, XZ_CONNECTED);
    } else if (event == WEBSOCKET_EVENT_DISCONNECTED) {
        // IDF sets the failure type on disconnect. Earlier error events may have unset TLS fields.
        const esp_websocket_error_codes_t *error = e ? &e->error_handle : NULL;
        if (error && error->error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
            transport_error(t, "WebSocket", error->error_type, error->esp_tls_last_esp_err, error->esp_tls_stack_err,
                            error->esp_tls_cert_verify_flags, error->esp_transport_sock_errno, error->esp_ws_handshake_status_code);
        } else if (error && error->error_type != WEBSOCKET_ERROR_TYPE_NONE) {
            transport_error(t, "WebSocket", error->error_type, ESP_OK, 0, 0, 0, error->esp_ws_handshake_status_code);
        } else {
            notify(t, XZ_CLOSED);
        }
    } else if (event == WEBSOCKET_EVENT_DATA && e->op_code <= WS_BINARY) {
        fragment(t, e->op_code, e->data_ptr, e->data_len, e->payload_offset, e->payload_len, e->fin, 0);
    } else if (event == WEBSOCKET_EVENT_DATA && e->op_code == WS_CLOSE) {
        notify(t, XZ_CLOSED);
    }
}

static void on_mqtt(void *arg, esp_event_base_t base, int32_t event, void *data)
{
    xz_transport_t t = arg;
    esp_mqtt_event_handle_t e = data;
    if (event == MQTT_EVENT_CONNECTED) {
        atomic_store(&t->connected, true);
        notify(t, XZ_CONNECTED);
    } else if (event == MQTT_EVENT_ERROR && e && e->error_handle) {
        atomic_store(&t->connected, false);
        const esp_mqtt_error_codes_t *error = e->error_handle;
        transport_error(t, "MQTT", error->error_type, error->esp_tls_last_esp_err, error->esp_tls_stack_err,
                        error->esp_tls_cert_verify_flags, error->esp_transport_sock_errno, error->connect_return_code);
    } else if (event == MQTT_EVENT_DISCONNECTED) {
        atomic_store(&t->connected, false);
        notify(t, XZ_CLOSED);
    } else if (event == MQTT_EVENT_DATA) {
        uint32_t gen = atomic_load(&t->generation);
        fragment(t, WS_TEXT, e->data, e->data_len, e->current_data_offset, e->total_data_len, true, gen);
    }
}

bool xz_transport_connected(xz_transport_t t)
{
    return t && atomic_load(&t->connected) && !atomic_load(&t->overflow);
}

void xz_transport_begin_audio(xz_transport_t t, uint32_t generation)
{
    atomic_store(&t->generation, generation);
}

void xz_transport_end_audio(xz_transport_t t)
{
    atomic_store(&t->generation, 0);
    if (t->udp >= 0) {
        close(t->udp);
        t->udp = -1;
    }
    if (t->key) {
        psa_destroy_key(t->key);
        t->key = 0;
    }
    if (t->probe_key) {
        psa_destroy_key(t->probe_key);
        t->probe_key = 0;
    }
    t->tx_seq = t->rx_seq = t->probe_seq = t->attempts = 0;
    t->next_probe_us = t->probe_start_us = 0;
    memset(t->nonce, 0, sizeof(t->nonce));
    memset(t->ping, 0, sizeof(t->ping));
    memset(t->wire, 0, sizeof(t->wire));
}

void xz_transport_close(xz_transport_t t)
{
    if (!t) {
        return;
    }
    if (t->ws) {
        if (t->started) {
            esp_websocket_client_stop(t->ws);
        }
        esp_websocket_client_destroy(t->ws);
    }
    if (t->mqtt) {
        if (t->started) {
            esp_mqtt_client_stop(t->mqtt);
        }
        esp_mqtt_client_destroy(t->mqtt);
    }
    xz_transport_end_audio(t);
    if (t->rx) {
        xz_packet_t *p;
        while (xQueueReceive(t->rx, &p, 0)) {
            free(p);
        }
        vQueueDelete(t->rx);
    }
    free(t->partial);
    free(t);
}

static esp_err_t open_ws(xz_transport_t t)
{
    const xz_endpoint_t *ep = t->ep;
    char headers[1200];
    snprintf(headers, sizeof(headers), "Device-Id: %s\r\nClient-Id: %s\r\nProtocol-Version: %d\r\n%s%s%s%s",
             ep->device_id, ep->uuid, ep->version, ep->token[0] ? "Authorization: " : "",
             ep->token[0] && !strchr(ep->token, ' ') ? "Bearer " : "", ep->token, ep->token[0] ? "\r\n" : "");
    esp_websocket_client_config_t config = {.uri = ep->endpoint, .headers = headers,
                                            .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_reconnect = true,
                                            .network_timeout_ms = XZ_NETWORK_TIMEOUT_MS, .buffer_size = 2048
                                           };
    t->ws = esp_websocket_client_init(&config);
    if (!t->ws) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_websocket_register_events(t->ws, WEBSOCKET_EVENT_ANY, on_ws, t);
    return err == ESP_OK ? esp_websocket_client_start(t->ws) : err;
}

static esp_err_t open_mqtt(xz_transport_t t)
{
    const xz_endpoint_t *ep = t->ep;
    char uri[XIAOZHI_URL_BYTES + 16];
    // Xiaozhi uses TLS on 8883; other explicit ports follow the upstream TCP convention.
    const char *port = strrchr(ep->endpoint, ':');
    if (strstr(ep->endpoint, "://")) {
        if (strncmp(ep->endpoint, "mqtt://", 7) && strncmp(ep->endpoint, "mqtts://", 8)) {
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(uri, ep->endpoint, sizeof(uri));
    } else {
        snprintf(uri, sizeof(uri), "%s://%s%s", !port || !strcmp(port, ":8883") ? "mqtts" : "mqtt",
                 ep->endpoint, port ? "" : ":8883");
    }
    esp_mqtt_client_config_t config = {.broker.address.uri = uri,
                                       .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
                                       .credentials.client_id = ep->client, .credentials.username = ep->username,
                                       .credentials.authentication.password = ep->password, .network.timeout_ms = XZ_NETWORK_TIMEOUT_MS,
                                       .network.disable_auto_reconnect = true, .session.keepalive = 240
                                      };
    t->mqtt = esp_mqtt_client_init(&config);
    if (!t->mqtt) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_mqtt_client_register_event(t->mqtt, ESP_EVENT_ANY_ID, on_mqtt, t);
    return err == ESP_OK ? esp_mqtt_client_start(t->mqtt) : err;
}

esp_err_t xz_transport_open(const xz_endpoint_t *ep, SemaphoreHandle_t wake, xz_transport_t *out)
{
    *out = NULL;
    xz_transport_t t = calloc(1, sizeof(*t));
    if (!t) {
        return ESP_ERR_NO_MEM;
    }
    t->udp = -1;
    t->ep = ep;
    t->wake = wake;
    t->rx = xQueueCreate(RX_DEPTH, sizeof(xz_packet_t *));
    esp_err_t err = !t->rx ? ESP_ERR_NO_MEM : ep->mqtt ? open_mqtt(t) : open_ws(t);
    if (err != ESP_OK) {
        xz_transport_close(t);
        return err;
    }
    t->started = true;
    *out = t;
    return ESP_OK;
}

esp_err_t xz_transport_json(xz_transport_t t, const cJSON *json)
{
    char *text = cJSON_PrintUnformatted(json);
    if (!text) {
        return ESP_ERR_NO_MEM;
    }
    int size = strlen(text);
    bool sent = t->mqtt ? esp_mqtt_client_publish(t->mqtt, t->ep->topic, text, size, 0, 0) >= 0 :
                esp_websocket_client_send_text(t->ws, text, size, pdMS_TO_TICKS(XZ_IO_MS)) == size;
    cJSON_free(text);
    return sent ? ESP_OK : ESP_FAIL;
}

static int digit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool decode_hex(const char *hex, uint8_t out[16])
{
    if (!hex || strlen(hex) != 32) {
        return false;
    }
    for (size_t i = 0; i < 16; ++i) {
        int hi = digit(hex[2 * i]), lo = digit(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (hi << 4) | lo;
    }
    return true;
}

static esp_err_t probe_update(xz_transport_t t)
{
    // Send the same authenticated PING at 0, 1 and 3 s. Each deadline is relative to the first attempt.
    static const int32_t deadlines_us[] = {1000000, 3000000, UDP_PROBE_TIMEOUT_US};
    int64_t now = esp_timer_get_time();
    if (!t->probe_key || now < t->next_probe_us) {
        return ESP_OK;
    }
    if (!t->attempts) {
        if (t->probe_seq == UINT32_MAX) {
            return ESP_ERR_INVALID_STATE;
        }
        t->ping[0] = UDP_PING;
        put16(t->ping + 2, UDP_PROBE_TAG);
        memcpy(t->ping + 4, t->nonce + 4, 4);
        put32(t->ping + 12, ++t->probe_seq);
        size_t length = 0;
        if (psa_mac_compute(t->probe_key, UDP_PROBE_ALG, t->ping, UDP_HEADER,
                            t->ping + UDP_HEADER, UDP_PROBE_TAG, &length) != PSA_SUCCESS || length != UDP_PROBE_TAG) {
            return ESP_FAIL;
        }
        t->probe_start_us = now;
    }
    if (now - t->probe_start_us >= UDP_PROBE_TIMEOUT_US) {
        return ESP_ERR_TIMEOUT;
    }
    t->next_probe_us = t->probe_start_us + deadlines_us[t->attempts++];
    if (send(t->udp, t->ping, sizeof(t->ping), MSG_DONTWAIT) != (ssize_t)sizeof(t->ping)) {
        ESP_LOGD("xiaozhi", "UDP probe send failed: %d", errno);
    }
    return ESP_OK;
}

static void probe_reply(xz_transport_t t, size_t length)
{
    int64_t now = esp_timer_get_time();
    if (!t->attempts || length != sizeof(t->ping) || now - t->probe_start_us >= UDP_PROBE_TIMEOUT_US ||
            memcmp(t->wire + 1, t->ping + 1, UDP_HEADER - 1) ||
            psa_mac_verify(t->probe_key, UDP_PROBE_ALG, t->wire, UDP_HEADER,
                           t->wire + UDP_HEADER, UDP_PROBE_TAG) != PSA_SUCCESS) {
        return;
    }
    t->attempts = 0;
    t->next_probe_us = now + UDP_PROBE_INTERVAL_US + esp_random() % (UDP_PROBE_INTERVAL_US / 10);
}

esp_err_t xz_transport_hello(xz_transport_t t, const cJSON *hello)
{
    const char *transport = xz_string(hello, "transport");
    if (!transport || strcmp(transport, t->mqtt ? "udp" : "websocket")) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!t->mqtt) {
        return ESP_OK;
    }
    const cJSON *udp = cJSON_GetObjectItemCaseSensitive(hello, "udp");
    const cJSON *features = cJSON_GetObjectItemCaseSensitive(hello, "features");
    const cJSON *probe = cJSON_GetObjectItemCaseSensitive(features, "udp_probe");
    if ((features && !cJSON_IsObject(features)) || (probe && !cJSON_IsBool(probe))) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(udp, "port");
    const char *host = xz_string(udp, "server");
    uint8_t key[16];
    if (!host || !cJSON_IsNumber(port) || port->valueint < 1 || port->valueint > UINT16_MAX ||
            !decode_hex(xz_string(udp, "nonce"), t->nonce) || !decode_hex(xz_string(udp, "key"), key)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CTR);
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_status_t status = psa_crypto_init();
    if (status == PSA_SUCCESS) {
        status = psa_import_key(&attr, key, sizeof(key), &t->key);
    }
    if (status == PSA_SUCCESS && cJSON_IsTrue(probe)) {
        psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
        psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_VERIFY_MESSAGE);
        psa_set_key_algorithm(&attr, UDP_PROBE_ALG);
        status = psa_import_key(&attr, key, sizeof(key), &t->probe_key);
    }
    psa_reset_key_attributes(&attr);
    if (status != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    struct addrinfo hint = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *addr = NULL;
    char service[8];
    snprintf(service, sizeof(service), "%d", port->valueint);
    if (getaddrinfo(host, service, &hint, &addr) || !addr) {
        return ESP_ERR_NOT_FOUND;
    }
    t->udp = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
    int ok = t->udp < 0 ? -1 : connect(t->udp, addr->ai_addr, addr->ai_addrlen);
    freeaddrinfo(addr);
    return ok ? ESP_FAIL : probe_update(t);
}

static esp_err_t aes_ctr(xz_transport_t t, const uint8_t *iv, const uint8_t *src, uint8_t *dst, size_t n)
{
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    size_t written = 0, tail = 0;
    uint8_t last[16];
    psa_status_t err = psa_cipher_encrypt_setup(&op, t->key, PSA_ALG_CTR);
    if (err == PSA_SUCCESS) {
        err = psa_cipher_set_iv(&op, iv, UDP_HEADER);
    }
    if (err == PSA_SUCCESS) {
        err = psa_cipher_update(&op, src, n, dst, n, &written);
    }
    if (err == PSA_SUCCESS) {
        err = psa_cipher_finish(&op, last, sizeof(last), &tail);
    }
    psa_cipher_abort(&op);
    return err == PSA_SUCCESS && written == n && !tail ? ESP_OK : ESP_FAIL;
}

static bool udp_tx_busy(int error)
{
    return error == ENOMEM || error == ENOBUFS || error == EAGAIN || error == EWOULDBLOCK;
}

static esp_err_t send_udp_audio(xz_transport_t t, size_t bytes, bool *sent)
{
    ssize_t n = send(t->udp, t->wire, bytes, MSG_DONTWAIT);
    if (n < 0 && udp_tx_busy(errno)) {
        // A full Wi-Fi TX buffer may clear before the next real-time frame is due.
        vTaskDelay(UDP_TX_RETRY_TICKS);
        n = send(t->udp, t->wire, bytes, MSG_DONTWAIT);
    }
    *sent = n == (ssize_t)bytes;
    return *sent || (n < 0 && udp_tx_busy(errno)) ? ESP_OK : ESP_FAIL;
}

esp_err_t xz_transport_audio(xz_transport_t t, const uint8_t *data, size_t len, bool *sent)
{
    *sent = false;
    if (!len || len > XZ_OPUS_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *wire = t->wire;
    size_t header = 0;
    if (t->mqtt) {
        if (t->udp < 0 || t->tx_seq == UINT32_MAX) {
            return ESP_ERR_INVALID_STATE;
        }
        memcpy(wire, t->nonce, UDP_HEADER);
        put16(wire + 2, len);
        put32(wire + 8, 0);
        put32(wire + 12, ++t->tx_seq);
        esp_err_t err = aes_ctr(t, wire, data, wire + UDP_HEADER, len);
        if (err != ESP_OK) {
            return err;
        }
        return send_udp_audio(t, UDP_HEADER + len, sent);
    }
    if (t->ep->version == 2) {
        header = WS_V2_HEADER;
        memset(wire, 0, header);
        put16(wire, 2);
        put32(wire + 12, len);
    } else if (t->ep->version == 3) {
        header = WS_V3_HEADER;
        memset(wire, 0, header);
        put16(wire + 2, len);
    }
    memcpy(wire + header, data, len);
    *sent = esp_websocket_client_send_bin(t->ws, (const char *)wire, header + len, pdMS_TO_TICKS(XZ_IO_MS)) == (int)(header + len);
    return *sent ? ESP_OK : ESP_FAIL;
}

esp_err_t xz_transport_poll(xz_transport_t t, xz_packet_t **out, uint32_t wait_ms)
{
    *out = NULL;
    if (atomic_load(&t->overflow)) {
        return ESP_ERR_NO_MEM;
    }
    xz_packet_t *p = NULL;
    if (xQueueReceive(t->rx, &p, pdMS_TO_TICKS(wait_ms))) {
        if (p->type == XZ_AUDIO) {
            size_t h = t->ep->version == 2 ? WS_V2_HEADER : t->ep->version == 3 ? WS_V3_HEADER : 0;
            if (p->size <= h || p->size - h > XZ_OPUS_BYTES ||
                    (h == WS_V2_HEADER && (read16(p->data) != 2 || read16(p->data + 2) || read32(p->data + 12) != p->size - h)) ||
                    (h == WS_V3_HEADER && (p->data[0] || read16(p->data + 2) != p->size - h))) {
                free(p);
                return ESP_ERR_INVALID_RESPONSE;
            }
            p->size -= h;
            memmove(p->data, p->data + h, p->size);
        }
        *out = p;
        return ESP_OK;
    }
    if (t->udp < 0) {
        return ESP_OK;
    }
    esp_err_t probe_err = probe_update(t);
    if (probe_err != ESP_OK) {
        *out = failure_packet(probe_err, probe_err == ESP_ERR_TIMEOUT ? "UDP probe timeout" : "UDP probe failed");
        return *out ? ESP_OK : probe_err;
    }
    ssize_t n = recv(t->udp, t->wire, sizeof(t->wire), MSG_DONTWAIT);
    if (n < 0) {
        return errno == EWOULDBLOCK || errno == EAGAIN ? ESP_OK : ESP_FAIL;
    }
    if (n > 0 && t->wire[0] == UDP_PONG) {
        probe_reply(t, (size_t)n);
        return ESP_OK;
    }
    if (n <= UDP_HEADER || t->wire[0] != 1 || n - UDP_HEADER > XZ_OPUS_BYTES ||
            read16(t->wire + 2) != n - UDP_HEADER || read32(t->wire + 12) <= t->rx_seq) {
        return ESP_OK;
    }
    size_t len = (size_t)n - UDP_HEADER;
    p = heap_caps_malloc_prefer(sizeof(*p) + len, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
    if (!p) {
        return ESP_ERR_NO_MEM;
    }
    p->type = XZ_AUDIO;
    p->size = len;
    esp_err_t err = aes_ctr(t, t->wire, t->wire + UDP_HEADER, p->data, len);
    if (err != ESP_OK) {
        free(p);
        return err;
    }
    t->rx_seq = read32(t->wire + 12);
    *out = p;
    return ESP_OK;
}
