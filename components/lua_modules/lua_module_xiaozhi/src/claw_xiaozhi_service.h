/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "agent_host.h"
#include "claw_app_service.h"
#include "claw_im_session.h"
#include "claw_im_gateway.h"
#include "claw_event_router.h"
#include "claw_service_ref.h"
#include "xiaozhi_settings.h"

typedef struct claw_xiaozhi_service *claw_xiaozhi_handle_t;

typedef struct {
    claw_event_router_handle_t router;
    agent_host_handle_t agent;
    claw_im_session_handle_t sessions;
    claw_im_catalog_handle_t catalog;
    claw_im_gateway_handle_t gateway;
    const char *board;
    const char *status_script;
    const char *script_store_dir; /*!< DATA directory for durable script records. */
    size_t max_script_bytes; /*!< Same source limit as the injected Lua runtime. */
    bool worker_stack_in_psram; /*!< Require an external voice stack and flash auto-suspend for NVS access. */
    /** Optional, nonblocking notification on the worker after local wake admission. */
    void (*on_wake)(void *ctx, uint32_t generation);
    void *wake_ctx;
    claw_app_service_handle_t apps; /*!< Optional desktop service, borrowed until voice shutdown. */
    void (*on_app_open)(void *ctx, uint32_t generation); /*!< Reveal the App admitted by this conversation. */
    void *app_open_ctx;
} claw_xiaozhi_config_t;

typedef struct {
    char state[24];
    bool binding_session; /*!< This generation handles binding only. In ready state binding succeeded. */
    char activation_code[32];
    char activation_url[XIAOZHI_URL_BYTES]; /*!< Human-facing console URL, when supplied. */
    char activation_hint[256]; /*!< Console URL or binding instructions, valid while pairing. */
    char transport_error[128];
    esp_err_t error;
    uint32_t generation, sent_frames, played_frames, lua_calls, agent_calls;
    char last_opened_app[APP_REGISTRY_ID_MAX_LEN + 1]; /*!< Last accepted desktop App ID in this conversation. */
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
/** Poll from revision zero, then pass back the last revision. Each buffer needs room for "…" and NUL. */
esp_err_t claw_xiaozhi_try_read(claw_xiaozhi_handle_t service, uint32_t generation, uint32_t after,
                                claw_xiaozhi_update_t *out, const claw_xiaozhi_text_t *text);
/** Validate and persist a snapshot of the Lua file for direct calls, including after reboot. */
esp_err_t claw_xiaozhi_register_script(claw_xiaozhi_handle_t service, const char *name, const char *description,
                                       const char *path, uint32_t timeout_ms);
/** Close admission and drain within the caller's timeout. A timeout retains the owner for retry. */
esp_err_t claw_xiaozhi_stop(claw_xiaozhi_handle_t service, uint32_t timeout_ms);
esp_err_t claw_xiaozhi_delete(claw_xiaozhi_handle_t service);

/** Native router hooks. Only a live, matching delegation may accept input.
 * On ESP_OK the worker owns completion until it calls control->complete. */
esp_err_t claw_xiaozhi_route_input(claw_xiaozhi_handle_t service, const claw_execution_context_t *ctx,
                                   const char *text, const agent_host_input_control_t *control);
/** Observe lifecycle before publishing. True consumes a voice-only approval or error. */
bool claw_xiaozhi_agent_event(claw_xiaozhi_handle_t service, const agent_host_event_t *view, const char *outbound_id);
/** Reports dropped and failed native inbound/outbound routes. */
void claw_xiaozhi_route_finished(claw_xiaozhi_handle_t service, const claw_event_t *event, esp_err_t error);
