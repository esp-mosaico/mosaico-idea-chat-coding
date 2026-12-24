/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "claw_event_router.h"
#include "claw_service_ref.h"
#include "xiaozhi_settings.h"

typedef struct claw_xiaozhi_service *claw_xiaozhi_handle_t;

#if CONFIG_APP_XIAOZHI_EVAL
struct cJSON;
/**
 * @brief Start an isolated PCM evaluation or read the current generation.
 * @param[in] s Voice service.
 * @param[in,out] pcm Owned heap buffer of mono S16LE at 16 kHz. Pass NULL to poll.
 *                    On transfer, *pcm is cleared. The caller frees any remaining buffer.
 * @param[in] bytes PCM byte count, zero when polling.
 * @param[out] out Caller-owned JSON object. The trace is visible only after the worker stops.
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if busy or disabled, or an argument/allocation error.
 */
esp_err_t claw_xiaozhi_eval(claw_xiaozhi_handle_t s, char **pcm, size_t bytes, struct cJSON *out);
#endif

#define CLAW_XIAOZHI_APP_ID_BYTES 64

#define CLAW_XIAOZHI_TITLE_BYTES 97

/** A transport may signal admission once, then delivers progress and one terminal notification.
 *  The admission callback runs on the Agent worker and must not wait or perform I/O. */
typedef enum {
    CLAW_VOICE_PROGRESS, CLAW_VOICE_DONE, CLAW_VOICE_FAILED, CLAW_VOICE_BUSY, CLAW_VOICE_TIMEOUT, CLAW_VOICE_CANCELLED,
    CLAW_VOICE_UNKNOWN, CLAW_VOICE_ADMITTED
} claw_voice_outcome_t;

typedef struct {
    claw_voice_outcome_t outcome;
    uint32_t session_id, request_id;
    const char *title, *approval_tool;
    const char *delivery_error, *session_error; /*!< Static codes independent of the turn outcome */
    claw_result_handle_t result; /*!< Borrowed until the notification returns */
} claw_voice_update_t;

typedef struct {
    uint32_t id, target;
    const char *correlation, *text;
    int64_t deadline_us;
    size_t max_text_bytes;
    void (*notify)(void *ctx, const claw_voice_update_t *update);
    void *ctx;
} claw_voice_prompt_t;

/** Host-owned channel. Publish copies its inputs and never notifies inline.
 *  Cancel requests asynchronous retirement. Title reads a bounded cached name. */
typedef struct {
    void *ctx;
    esp_err_t (*publish)(void *ctx, const claw_voice_prompt_t *prompt);
    void (*cancel)(void *ctx, uint32_t id);
    esp_err_t (*enable)(void *ctx, bool enable);
    bool (*title)(void *ctx, uint32_t session_id, char *title, size_t capacity);
    bool (*is_command)(const char *text);
    claw_router_native_fn sessions;
} claw_voice_channel_t;

typedef struct {
    claw_event_router_handle_t router;
    claw_voice_channel_t channel;
    const char *board;
    bool worker_stack_in_psram; /*!< Require an external voice stack and flash auto-suspend for NVS access. */
    /** Optional, nonblocking notification on the worker after local wake admission. */
    void (*on_wake)(void *ctx, uint32_t generation);
    void *wake_ctx;
    claw_router_native_fn apps; /*!< Optional trusted App responder, invoked only by the Router. */
    void *apps_ctx; /*!< Borrowed until the Router has drained. */
} claw_xiaozhi_config_t;

typedef struct {
    char state[24];
    bool binding_session; /*!< This generation handles binding only. In ready state binding succeeded. */
    char activation_code[32];
    char activation_url[XIAOZHI_URL_BYTES]; /*!< Human-facing console URL, when supplied. */
    char activation_hint[256]; /*!< Console URL or binding instructions, valid while pairing. */
    char transport_error[128];
    esp_err_t error;
    uint32_t generation, sent_frames, played_frames, agent_calls;
    char last_opened_app[CLAW_XIAOZHI_APP_ID_BYTES]; /*!< Last accepted foreground App ID in this conversation. */
    uint32_t agent_hint_id; /*!< Last task number sent as a prompt in this conversation, or zero. */
    bool agent_hint_read;  /*!< A terminal MCP reply for that prompt was sent during its turn. */
    bool mqtt_connected; /*!< The service has an open MQTT control connection. */
    bool wake_active;    /*!< Local detector holds the system microphone while idle. */
    esp_err_t wake_error; /*!< Detector failure does not prevent manual conversation. */
} claw_xiaozhi_status_t;

#define CLAW_XIAOZHI_CHAT_TURNS 20
#define CLAW_XIAOZHI_TOOL_NAME 64

/** One changed turn in revision order. Phase strings are static literals. */
typedef struct {
    claw_xiaozhi_status_t status;
    uint32_t first, turn, revision;
    bool more, waiting, calling_tool, subtitles_unavailable;
    char tool[CLAW_XIAOZHI_TOOL_NAME];
    const char *tool_phase;
    uint32_t background_task;
    const char *task_phase;
    const char *task_delivery_error; /*!< Static transport error independent of task_phase */
} claw_xiaozhi_update_t;

/** Reader-owned buffers. The result is retained for an already completed task. */
typedef struct {
    char *user, *reply, *result;
    size_t user_size, reply_size, result_size;
    uint32_t completed_task;
} claw_xiaozhi_text_t;

/** Application-owned control object. Borrowed dependencies outlive stop and delete. */
esp_err_t claw_xiaozhi_create(const claw_xiaozhi_config_t *config, claw_xiaozhi_handle_t *out);
esp_err_t claw_xiaozhi_apply_settings(claw_xiaozhi_handle_t service, const xiaozhi_settings_t *settings);
claw_service_ref_handle_t claw_xiaozhi_get_ref(claw_xiaozhi_handle_t service);
/** Idempotent admission. Connection, activation and audio work run on the service worker. */
esp_err_t claw_xiaozhi_start_conversation(claw_xiaozhi_handle_t service);
esp_err_t claw_xiaozhi_end_conversation(claw_xiaozhi_handle_t service);
esp_err_t claw_xiaozhi_status(claw_xiaozhi_handle_t service, claw_xiaozhi_status_t *status);
/** Start or join atomically. Only a new session sets owned. Busy readers retry ESP_ERR_NOT_FINISHED. */
esp_err_t claw_xiaozhi_try_open(claw_xiaozhi_handle_t service, uint32_t *generation, bool *owned);
/** Request shutdown of this generation only. ESP_ERR_INVALID_STATE means it was replaced. */
esp_err_t claw_xiaozhi_try_end(claw_xiaozhi_handle_t service, uint32_t generation);
/** Read current status and conversation flags without joining a session or reading any turns. */
esp_err_t claw_xiaozhi_try_peek(claw_xiaozhi_handle_t service, claw_xiaozhi_update_t *out);
/** Poll from revision zero, then pass back the last revision. Each buffer needs room for "…" and NUL. */
esp_err_t claw_xiaozhi_try_read(claw_xiaozhi_handle_t service, uint32_t generation, uint32_t after,
                                claw_xiaozhi_update_t *out, const claw_xiaozhi_text_t *text);
/** Close admission and drain within the caller's timeout. A timeout retains the owner for retry. */
esp_err_t claw_xiaozhi_stop(claw_xiaozhi_handle_t service, uint32_t timeout_ms);
esp_err_t claw_xiaozhi_delete(claw_xiaozhi_handle_t service);

/** Accept a presentation notification only for the current live conversation. */
bool claw_xiaozhi_note_app_opened(claw_xiaozhi_handle_t service, uint32_t generation, const char *app_id);
