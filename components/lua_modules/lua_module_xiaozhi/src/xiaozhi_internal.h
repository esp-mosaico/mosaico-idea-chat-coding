/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdatomic.h>
#include "cJSON.h"
#include "claw_xiaozhi_service.h"
#include "lua.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define XZ_FRAME_MS 60
#define XZ_INPUT_HZ 16000
#define XZ_OPUS_BYTES 1275
#define XZ_TOOL_LIMIT 8
#define XZ_TOOL_NAME CLAW_XIAOZHI_TOOL_NAME
#define XZ_TOOL_TIMEOUT_MS 15000
#define XZ_SESSION_BYTES 128
#define XZ_IO_MS 3000
#define XZ_NETWORK_TIMEOUT_MS 10000
#define XZ_WIRE_LIMIT 16384
#define XZ_TOOL_RESULT_BYTES 4096
#define XZ_CHAT_TURNS CLAW_XIAOZHI_CHAT_TURNS
#define XZ_USER_BYTES 768
#define XZ_REPLY_BYTES 2048
#define XZ_ASK_AGENT "ask_agent"
#define XZ_GET_AGENT "get_agent_result"
#define XZ_CANCEL_AGENT "cancel_agent_task"
#define XZ_AGENT_HISTORY 4
#define XZ_AGENT_INLINE_MS 3000

typedef enum {
    XZ_AGENT_RUNNING, XZ_AGENT_CANCELLING, XZ_AGENT_DONE, XZ_AGENT_FAILED, XZ_AGENT_TIMEOUT, XZ_AGENT_CANCELLED
} xz_agent_phase_t;

typedef struct {
    uint32_t id;
    xz_agent_phase_t phase;
    char text[XZ_TOOL_RESULT_BYTES];
} xz_agent_result_t;

typedef struct xz_agent_job *xz_agent_job_t;

typedef struct {
    uint32_t id, revision;
    char user[XZ_USER_BYTES], reply[XZ_REPLY_BYTES], tool[XZ_TOOL_NAME];
    const char *phase; // Static strings only. Never retain tool arguments or results.
    bool reply_full;
} xz_turn_t;

typedef struct {
    uint32_t latest, revision;
    bool waiting;
    xz_turn_t turns[XZ_CHAT_TURNS];
} xz_chat_t;

typedef struct {
    char name[XZ_TOOL_NAME], description[160], path[CLAW_LUA_JOB_PATH_SIZE];
    uint32_t timeout_ms;
} xz_script_t;

struct claw_xiaozhi_service {
    SemaphoreHandle_t mutex, done, wake;
    claw_service_ref_handle_t ref;
    bool enabled, draining, worker_live; // Protected by mutex. Only the worker owns network handles.
    bool running; // A conversation was admitted. Idle MQTT does not count.
    bool refresh_tools; // Republish a changed catalogue on the next MQTT connection.
    bool worker_stack_in_psram; // Fixed at service creation.
    atomic_bool ending;
    claw_xiaozhi_status_t status;
    xz_chat_t *chat; // Bounded PSRAM ring; all accesses under mutex.
    xiaozhi_settings_t settings;
    claw_lua_runtime_handle_t lua;
    agent_host_handle_t agent;
    uint32_t last_task_id;
    xz_agent_job_t jobs[XZ_AGENT_HISTORY]; // Newest first. Only jobs[0] can be active.
    char board[80];
    xz_script_t scripts[XZ_TOOL_LIMIT];
    size_t script_count;
};

typedef struct {
    char endpoint[XIAOZHI_URL_BYTES], token[768], client[128], username[768], password[768], topic[128];
    char device_id[18], uuid[37];
    bool mqtt;
    int version;
} xz_endpoint_t;

typedef enum { XZ_CONNECTED, XZ_CLOSED, XZ_JSON, XZ_AUDIO } xz_packet_type_t;
typedef struct {
    xz_packet_type_t type;
    size_t size;
    esp_err_t error;
    uint32_t generation; // MQTT data is stamped when its first fragment arrives.
    uint8_t data[];
} xz_packet_t;
typedef struct xz_transport *xz_transport_t;
typedef struct xz_audio *xz_audio_t;
typedef struct xz_tools *xz_tools_t;

void xz_state(claw_xiaozhi_handle_t s, const char *state, esp_err_t error);
void xz_activation(claw_xiaozhi_handle_t s, const char *code);
esp_err_t xz_start(claw_xiaozhi_handle_t s, uint32_t *owned_generation);
esp_err_t xz_end(claw_xiaozhi_handle_t s, uint32_t generation);
void xz_chat_text(claw_xiaozhi_handle_t s, bool user, const char *text);
uint32_t xz_chat_tool(claw_xiaozhi_handle_t s, const char *name, const char *phase);
void xz_chat_complete(claw_xiaozhi_handle_t s, uint32_t turn, const char *phase);
int xz_open_chat(lua_State *L);
esp_err_t xz_bootstrap(claw_xiaozhi_handle_t s, xz_endpoint_t *out, bool interactive);
esp_err_t xz_transport_open(const xz_endpoint_t *endpoint, SemaphoreHandle_t wake, xz_transport_t *out);
bool xz_transport_connected(xz_transport_t t);
void xz_transport_begin_audio(xz_transport_t t, uint32_t generation);
void xz_transport_end_audio(xz_transport_t t);
void xz_transport_close(xz_transport_t t);
esp_err_t xz_transport_json(xz_transport_t t, const cJSON *json);
esp_err_t xz_transport_audio(xz_transport_t t, const uint8_t *data, size_t len, bool *sent);
esp_err_t xz_transport_hello(xz_transport_t t, const cJSON *hello);
esp_err_t xz_transport_poll(xz_transport_t t, xz_packet_t **out, uint32_t wait_ms);
esp_err_t xz_audio_open(xz_audio_t *out);
void xz_audio_close(xz_audio_t a);
esp_err_t xz_audio_capture(xz_audio_t a, xz_transport_t t, bool *sent);
// With wait=false, defer decoding until a nominal frame fits in the mixer.
esp_err_t xz_audio_play(xz_audio_t a, uint8_t *packet, size_t bytes, bool wait);
esp_err_t xz_audio_drain(xz_audio_t a);
void xz_audio_clear_input(xz_audio_t a);
esp_err_t xz_tools_open(claw_xiaozhi_handle_t owner, xz_tools_t *out);
void xz_tools_close(xz_tools_t t);
esp_err_t xz_tools_message(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *rpc);
esp_err_t xz_tools_discovery(claw_xiaozhi_handle_t owner, xz_transport_t net, const cJSON *msg);
esp_err_t xz_tools_poll(xz_tools_t t, xz_transport_t net);
const char *xz_agent_phase_name(xz_agent_phase_t phase);
esp_err_t xz_agent_submit(claw_xiaozhi_handle_t s, const char *session, const cJSON *rpc, const char *text, uint32_t *id);
esp_err_t xz_agent_get(claw_xiaozhi_handle_t s, uint32_t id, bool cancel, xz_agent_result_t *out);
void xz_agent_detach(claw_xiaozhi_handle_t s, uint32_t id);
bool xz_agent_view_locked(claw_xiaozhi_handle_t s, xz_agent_result_t *view);
const xz_agent_result_t *xz_agent_background_locked(claw_xiaozhi_handle_t s);
void xz_agent_cancel_locked(xz_agent_job_t job);
esp_err_t xz_agent_stop(claw_xiaozhi_handle_t s, int64_t deadline);
static inline bool xz_same_id(const cJSON *a, const cJSON *b)
{
    if (cJSON_IsNumber(a) && cJSON_IsNumber(b)) {
        return a->valuedouble == b->valuedouble;
    }
    return cJSON_Compare(a, b, true);
}

static inline const char *xz_string(const cJSON *object, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
}
