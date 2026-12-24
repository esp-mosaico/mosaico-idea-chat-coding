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
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"

#define XZ_NVS "claw_xiaozhi"
#define XZ_RESPONSE_BYTES 8192
#define XZ_HTTP_TIMEOUT_MS 8000
#define XZ_OFFICIAL_CONSOLE_URL "https://xiaozhi.me/console/"
#define XZ_PAIR_WAIT_MS 180000
#define XZ_PAIR_POLL_MS 3000

typedef struct {
    char *data;
    size_t length;
    bool overflow;
} http_body_t;

typedef struct {
    char origin[XIAOZHI_URL_BYTES];
    xz_endpoint_t endpoint;
} endpoint_cache_t;

static esp_err_t receive_http(esp_http_client_event_t *event)
{
    http_body_t *body = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
        size_t count = (size_t)event->data_len;
        if (count > XZ_RESPONSE_BYTES - body->length) {
            body->overflow = true;
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy(body->data + body->length, event->data, count);
        body->length += count;
    }
    return ESP_OK;
}

static esp_err_t identity(nvs_handle_t nvs, xz_endpoint_t *out)
{
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) {
        return err;
    }
    snprintf(out->device_id, sizeof(out->device_id), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    size_t len = sizeof(out->uuid);
    err = nvs_get_str(nvs, "client_id", out->uuid, &len);
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        return err == ESP_OK && len != sizeof(out->uuid) ? ESP_ERR_INVALID_SIZE : err;
    }
    uint8_t id[16];
    esp_fill_random(id, sizeof(id));
    id[6] = (id[6] & 15) | 0x40;
    id[8] = (id[8] & 63) | 0x80;
    snprintf(out->uuid, sizeof(out->uuid), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7], id[8], id[9],
             id[10], id[11], id[12], id[13], id[14], id[15]);
    err = nvs_set_str(nvs, "client_id", out->uuid);
    return err == ESP_OK ? nvs_commit(nvs) : err;
}

static cJSON *make_query(const char *board, const xz_endpoint_t *ep)
{
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON *json = cJSON_CreateObject();
    cJSON *firmware = cJSON_AddObjectToObject(json, "application");
    cJSON *hw = cJSON_AddObjectToObject(json, "board");
    cJSON *proto = cJSON_AddObjectToObject(json, "protocol");
    cJSON *features = cJSON_AddObjectToObject(proto, "features");
    if (!cJSON_AddNumberToObject(json, "version", 2) || !cJSON_AddStringToObject(json, "language", "zh-CN") ||
            !cJSON_AddStringToObject(json, "uuid", ep->uuid) || !cJSON_AddStringToObject(json, "mac_address", ep->device_id) ||
            !cJSON_AddStringToObject(json, "chip_model_name", CONFIG_IDF_TARGET) ||
            !cJSON_AddStringToObject(firmware, "name", app->project_name) || !cJSON_AddStringToObject(firmware, "version", app->version) ||
            !cJSON_AddStringToObject(firmware, "idf_version", app->idf_ver) || !cJSON_AddStringToObject(hw, "type", board) ||
            !cJSON_AddStringToObject(hw, "name", board) || !cJSON_AddBoolToObject(features, "mcp", true) ||
            !cJSON_AddBoolToObject(features, "udp_probe", true)) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}

static esp_err_t post(const char *url, const char *board, const xz_endpoint_t *ep, const char *payload,
                      http_body_t *body, int *status)
{
    body->length = 0;
    body->overflow = false;
    char ua[128];
    snprintf(ua, sizeof(ua), "%s/%s", board, esp_app_get_description()->version);
    const esp_http_client_config_t config = {
        .url = url, .method = HTTP_METHOD_POST, .timeout_ms = XZ_HTTP_TIMEOUT_MS, .user_agent = ua,
        .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true, .event_handler = receive_http, .user_data = body
    };
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (!http) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_http_client_set_header(http, "Device-Id", ep->device_id);
    if (err == ESP_OK) {
        err = esp_http_client_set_header(http, "Client-Id", ep->uuid);
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(http, "Activation-Version", "1");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(http, "Accept-Language", "zh-CN");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(http, "Content-Type", "application/json");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_post_field(http, payload, strlen(payload));
    }
    if (err == ESP_OK) {
        err = esp_http_client_perform(http);
    }
    *status = esp_http_client_get_status_code(http);
    esp_http_client_cleanup(http);
    body->data[body->length] = 0;
    return body->overflow ? ESP_ERR_INVALID_SIZE : err;
}

static bool read_field(const cJSON *obj, const char *key, char *out, size_t cap, bool required)
{
    const char *s = xz_string(obj, key);
    if (!s) {
        return !required;
    }
    return (!required || *s) && strlcpy(out, s, cap) < cap && !strpbrk(s, "\r\n");
}

static esp_err_t parse_endpoint(const cJSON *json, xz_endpoint_t *out)
{
    const cJSON *mqtt = cJSON_GetObjectItemCaseSensitive(json, "mqtt");
    const cJSON *ws = cJSON_GetObjectItemCaseSensitive(json, "websocket");
    if (cJSON_IsObject(mqtt)) {
        out->mqtt = true;
        return read_field(mqtt, "endpoint", out->endpoint, sizeof(out->endpoint), true) &&
               read_field(mqtt, "client_id", out->client, sizeof(out->client), true) &&
               read_field(mqtt, "username", out->username, sizeof(out->username), false) &&
               read_field(mqtt, "password", out->password, sizeof(out->password), false) &&
               read_field(mqtt, "publish_topic", out->topic, sizeof(out->topic), true) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    }
    out->mqtt = false;
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(ws, "version");
    out->version = cJSON_IsNumber(version) ? version->valueint : 1;
    return read_field(ws, "url", out->endpoint, sizeof(out->endpoint), true) &&
           (!strncmp(out->endpoint, "wss://", 6) || !strncmp(out->endpoint, "ws://", 5)) &&
           read_field(ws, "token", out->token, sizeof(out->token), false) && out->version >= 1 && out->version <= 3
           ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

// Only a complete HTTP(S) address is suitable for a QR code. A provider can
// instead return free-form instructions, which are displayed as text.
static bool console_url(const char *value)
{
    if (!value || strlen(value) >= XIAOZHI_URL_BYTES || strpbrk(value, " \t\r\n")) {
        return false;
    }
    const char *host = !strncmp(value, "https://", 8) ? value + 8 : !strncmp(value, "http://", 7) ? value + 7 : NULL;
    return host && strcspn(host, "/?#") > 0;
}

static esp_err_t provision(claw_xiaozhi_handle_t s, xz_endpoint_t *ep, nvs_handle_t nvs, bool interactive)
{
    http_body_t body = {.data = malloc(XZ_RESPONSE_BYTES + 1)};
    cJSON *query = make_query(s->board, ep);
    char *request = query ? cJSON_PrintUnformatted(query) : NULL;
    cJSON_Delete(query);
    endpoint_cache_t *cache = calloc(1, sizeof(*cache));
    esp_err_t err = ESP_ERR_NO_MEM;
    if (!request || !body.data || !cache) {
        goto done;
    }
    size_t length = sizeof(*cache);
    const char *url = s->settings.xiaozhi_ota_url;
    bool cached = nvs_get_blob(nvs, "endpoint_v1", cache, &length) == ESP_OK && length == sizeof(*cache) &&
                  !strncmp(cache->origin, url, sizeof(cache->origin)) && !memcmp(cache->endpoint.uuid, ep->uuid, sizeof(ep->uuid));
    int status = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)XZ_PAIR_WAIT_MS * 1000;
    while (!atomic_load(&s->ending) && esp_timer_get_time() < deadline) {
        err = post(url, s->board, ep, request, &body, &status);
        if (err != ESP_OK) {
            if (cached && status <= 0) {
                *ep = cache->endpoint;
                err = ESP_OK;
            }
            break;
        }
        cJSON *reply = status == 200 ? cJSON_ParseWithLength(body.data, body.length) : NULL;
        if (!cJSON_IsObject(reply)) {
            cJSON_Delete(reply);
            err = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        const cJSON *activation = cJSON_GetObjectItemCaseSensitive(reply, "activation");
        const char *code = xz_string(activation, "code");
        const char *challenge = xz_string(activation, "challenge");
        if (!code && !challenge) {
            err = parse_endpoint(reply, ep);
            cJSON_Delete(reply);
            if (err == ESP_OK && (!cached || memcmp(&cache->endpoint, ep, sizeof(*ep)))) {
                strlcpy(cache->origin, url, sizeof(cache->origin));
                cache->endpoint = *ep;
                err = nvs_set_blob(nvs, "endpoint_v1", cache, sizeof(*cache));
                if (err == ESP_OK) {
                    err = nvs_commit(nvs);
                }
            }
            break;
        }
        // A binding request revokes the fallback for this identity and origin.
        if (cached) {
            err = nvs_erase_key(nvs, "endpoint_v1");
            if (err == ESP_OK) {
                err = nvs_commit(nvs);
            }
            if (err != ESP_OK) {
                cJSON_Delete(reply);
                break;
            }
        }
        cached = false;
        if (!interactive) {
            // Wait for a user request to display and poll a fresh activation code.
            cJSON_Delete(reply);
            err = ESP_ERR_NOT_FINISHED;
            break;
        }
        const char *hint = xz_string(activation, "message");
        const char *site = xz_string(activation, "url");
        if (!strcmp(url, XIAOZHI_DEFAULT_OTA_URL)) {
            site = XZ_OFFICIAL_CONSOLE_URL;
            hint = NULL;
        } else if (!console_url(site)) {
            site = console_url(hint) ? hint : NULL;
        }
        xz_activation(s, code ? code : "", site, hint ? hint : site);
        bool poll = challenge != NULL;
        cJSON_Delete(reply);
        char target[XIAOZHI_URL_BYTES + 10];
        snprintf(target, sizeof(target), "%s%sactivate", url, url[strlen(url) - 1] == '/' ? "" : "/");
        do {
            for (unsigned ms = 0; ms < XZ_PAIR_POLL_MS && !atomic_load(&s->ending); ms += 100) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (!poll || atomic_load(&s->ending) || esp_timer_get_time() >= deadline) {
                break;
            }
            if (!xz_network_ready()) {
                err = ESP_ERR_INVALID_STATE;
                goto done;
            }
            err = post(target, s->board, ep, "{}", &body, &status);
            if (err == ESP_OK && status == 200) {
                break;
            }
            if (err == ESP_OK && status != 202 && status < 500) {
                err = ESP_ERR_INVALID_RESPONSE;
                goto done;
            }
        } while (esp_timer_get_time() < deadline);
        err = ESP_ERR_TIMEOUT;
    }
done:
    free(cache);
    free(body.data);
    cJSON_free(request);
    return atomic_load(&s->ending) ? ESP_ERR_INVALID_STATE : err;
}

esp_err_t xz_bootstrap(claw_xiaozhi_handle_t s, xz_endpoint_t *out, bool interactive)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(XZ_NVS, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = identity(nvs, out);
        if (err == ESP_OK) {
            err = provision(s, out, nvs, interactive);
        }
        nvs_close(nvs);
    }
    return err;
}
