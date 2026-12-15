/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdatomic.h>
#include "xiaozhi_json.h"
#include "xz_script_registry.h"
#include "claw_xiaozhi_service.h"

_Static_assert(XZ_TOOL_NAME == CLAW_XIAOZHI_TOOL_NAME, "Tool names must fit voice receipts");
#include "claw_result.h"
#include "lua.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define XZ_FRAME_MS 60
#define XZ_INPUT_HZ 16000
#define XZ_OPUS_BYTES 1275
#define XZ_RPC_ID_BYTES 128
#define XZ_SESSION_BYTES 128
#define XZ_IO_MS 3000
#define XZ_NETWORK_TIMEOUT_MS 10000
#define XZ_WIRE_LIMIT 16384
#define XZ_TOOL_RESULT_BYTES 4096
#define XZ_CHAT_TURNS CLAW_XIAOZHI_CHAT_TURNS
#define XZ_USER_BYTES 768
#define XZ_REPLY_BYTES 2048
#define XZ_ASK_AGENT "ask_agent"
#define XZ_AGENT_SESSIONS "agent_sessions"
#define XZ_DESKTOP_APPS "desktop_apps"
#define XZ_GET_AGENT "get_agent_result"
#define XZ_CANCEL_AGENT "cancel_agent_task"
#define XZ_LUA_EXEC "lua_exec"
#define XZ_LUA_RUN "lua_run"
#define XZ_LUA_JOBS "lua_jobs"
#define XZ_LUA_STOP "lua_stop"
#define XZ_TASK_HISTORY 4
#define XZ_AGENT_INLINE_MS 3000
#define XZ_TASK_HINT_MS 60000
#define XZ_LUA_HINT "lua done"
#define XZ_AGENT_HINT "agent done"

typedef enum { XZ_EXEC, XZ_RUN, XZ_JOBS, XZ_STOP, XZ_METHOD_COUNT } xz_method_t;

typedef enum { XZ_AGENT, XZ_LUA, XZ_DIRECT, XZ_TASK_KINDS } xz_task_kind_t;

typedef enum {
    XZ_TASK_RUNNING, XZ_TASK_CANCELLING, XZ_TASK_DONE, XZ_TASK_FAILED, XZ_TASK_TIMEOUT, XZ_TASK_CANCELLED, XZ_TASK_BUSY, XZ_TASK_UNKNOWN
} xz_task_phase_t;

typedef struct {
    uint32_t id;
    xz_task_phase_t phase;
    claw_lua_job_id_t job_id;
    int64_t yield_at_us;
    bool detached;
    uint32_t claw_session_id, request_id;
    char approval_tool[XZ_TOOL_NAME];
    char title[CLAW_XIAOZHI_TITLE_BYTES];
    char script[XZ_TOOL_NAME]; // Registered Lua name, empty for Agent tasks.
    claw_result_handle_t payload;
    const char *delivery_error, *session_error; // Static code, independent of the execution phase.
} xz_task_result_t;

typedef struct xz_task *xz_task_t;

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
    xz_script_t *script;
    uint32_t timeout_ms;
    const uint32_t *yield_time_ms;
    bool background;
} xz_lua_call_t;

struct claw_xiaozhi_service {
    SemaphoreHandle_t mutex, done, wake;
    claw_service_ref_handle_t ref;
    bool enabled, draining, worker_live; // Protected by mutex. Only the worker owns network handles.
    bool running; // A conversation was admitted. Idle MQTT does not count.
    bool refresh_tools; // Republish a changed catalogue on the next MQTT connection.
    bool worker_stack_in_psram; // Fixed at service creation.
    void (*on_wake)(void *ctx, uint32_t generation);
    void *wake_ctx;
    claw_router_native_fn desktop;
    void *desktop_ctx;
    char methods[XZ_METHOD_COUNT][XZ_TOOL_NAME];
    char app_tool_name[XZ_TOOL_NAME]; // Selected after restoring published scripts, immutable after creation.
    uint32_t wake_revision; // Mutex-protected. Invalidates a pending detection on a settings change.
    atomic_bool ending;
    claw_xiaozhi_status_t status;
    xz_chat_t *chat; // Bounded PSRAM ring; all accesses under mutex.
    xiaozhi_settings_t settings;
    claw_event_router_handle_t router;
    claw_voice_channel_t channel;
    uint32_t last_task_id;
    xz_task_t jobs[XZ_TASK_KINDS][XZ_TASK_HISTORY]; // Newest first, one active job per kind.
    char board[80];
    xz_scripts_t published;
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
void xz_activation(claw_xiaozhi_handle_t s, const char *code, const char *url, const char *hint);
esp_err_t xz_start(claw_xiaozhi_handle_t s, uint32_t *owned_generation);
esp_err_t xz_end(claw_xiaozhi_handle_t s, uint32_t generation);
void xz_chat_begin(claw_xiaozhi_handle_t s, const char *utterance);
void xz_chat_reply(claw_xiaozhi_handle_t s, const char *text);
uint32_t xz_chat_tool(claw_xiaozhi_handle_t s, const char *name, const char *phase);
void xz_chat_complete(claw_xiaozhi_handle_t s, uint32_t turn, const char *phase);
int xz_open_chat(lua_State *L);
bool xz_network_ready(void);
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
// The worker opens playback first and attaches capture once the voice hello succeeds.
esp_err_t xz_audio_open(xz_audio_t *out);
esp_err_t xz_audio_open_input(xz_audio_t a);
void xz_audio_close(xz_audio_t a);
esp_err_t xz_audio_capture(xz_audio_t a, xz_transport_t t, bool *sent, bool *quiet);
// With wait=false, defer decoding until a nominal frame fits in the mixer.
esp_err_t xz_audio_play(xz_audio_t a, uint8_t *packet, size_t bytes, bool wait);
esp_err_t xz_audio_drain(xz_audio_t a);
esp_err_t xz_audio_clear_input(xz_audio_t a);
#if CONFIG_APP_XIAOZHI_WAKE_WORD
#define XZ_WAKE_REPLY_TEXT "我在"
esp_err_t xz_audio_wake_reply(xz_audio_t a, const atomic_bool *ending);
#endif
// The service worker owns the detector, including its SYSTEM microphone subscription.
typedef struct xz_wake *xz_wake_t;
esp_err_t xz_wake_open(SemaphoreHandle_t ready, xz_wake_t *out);
esp_err_t xz_wake_poll(xz_wake_t w, bool *detected);
void xz_wake_close(xz_wake_t w);
esp_err_t xz_tools_open(claw_xiaozhi_handle_t owner, xz_tools_t *out);
void xz_tools_close(xz_tools_t t);
esp_err_t xz_tools_message(xz_tools_t t, xz_transport_t net, const char *session, const cJSON *rpc);
esp_err_t xz_tools_discovery(claw_xiaozhi_handle_t owner, xz_transport_t net, const cJSON *msg);
esp_err_t xz_tools_poll(xz_tools_t t, xz_transport_t net);
// The conversation worker owns the hint turn, including the transport writes.
void xz_tools_on_listen(xz_tools_t t);
void xz_tools_on_quiet(xz_tools_t t, xz_transport_t net, const char *session);
bool xz_tools_hint_echo(xz_tools_t t, const char *text);
esp_err_t xz_init_scripts(claw_xiaozhi_handle_t s, const claw_xiaozhi_config_t *cfg);
esp_err_t xz_tools_notify(xz_tools_t t, xz_transport_t net, const char *session);
esp_err_t xz_add_tool_list(claw_xiaozhi_handle_t s, const cJSON *cursor, cJSON *result);
bool xz_builtin_name(const char *name, size_t length);
bool xz_lua_method(claw_xiaozhi_handle_t s, const char *name, size_t length);
// Snapshots must start zeroed. Refresh replaces the reference under the
// service lock. Drop the last reference after use, including on transport errors.
void xz_task_drop_payload(xz_task_result_t *result);
const char *xz_task_text(const xz_task_result_t *result);
esp_err_t xz_task_set_text(xz_task_result_t *result, const char *text);
const char *xz_task_phase_name(xz_task_phase_t phase);
const char *xz_lua_status_name(xz_task_phase_t phase);
// A registered script takes JSON arguments. NULL selects the Agent and takes prompt text.
esp_err_t xz_request_tool(claw_xiaozhi_handle_t s, const claw_execution_context_t *ctx, const char *id,
                          const char *name, const char *args, const claw_router_responder_t *responder,
                          claw_router_reply_fn callback, void *arg);
esp_err_t xz_task_submit(claw_xiaozhi_handle_t s, const char *session,
                         const xz_lua_call_t *lua, const char *input, uint32_t target, uint32_t *id);
esp_err_t xz_task_get(claw_xiaozhi_handle_t s, xz_task_kind_t kind, uint32_t id, bool cancel, xz_task_result_t *out);
bool xz_lua_try_yield(claw_xiaozhi_handle_t s, uint32_t id);
void xz_task_detach(claw_xiaozhi_handle_t s, xz_task_kind_t kind, uint32_t id, bool receipted);
void xz_task_dismiss_hint(claw_xiaozhi_handle_t s, xz_task_kind_t kind, uint32_t id);
uint32_t xz_task_take_hint(claw_xiaozhi_handle_t s, xz_task_kind_t kind, const char *session);
esp_err_t xz_lua_list(claw_xiaozhi_handle_t s, cJSON *list);
esp_err_t xz_lua_select(claw_xiaozhi_handle_t s, const char *job_id, bool cancel, xz_task_result_t *out);
esp_err_t xz_lua_tail(claw_xiaozhi_handle_t s, const char *job_id, uint64_t since, uint32_t max_bytes, char **out);
bool xz_task_view_locked(claw_xiaozhi_handle_t s, xz_task_result_t *view);
const xz_task_result_t *xz_task_background_locked(claw_xiaozhi_handle_t s);
void xz_tasks_cancel_locked(claw_xiaozhi_handle_t s);
esp_err_t xz_tasks_stop(claw_xiaozhi_handle_t s, int64_t deadline);
static inline bool xz_same_id(const cJSON *a, const cJSON *b)
{
    if (cJSON_IsNumber(a) && cJSON_IsNumber(b)) {
        return a->valuedouble == b->valuedouble;
    }
    return cJSON_Compare(a, b, true);
}
