/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "agent_host.h"
#include "claw_lua_runtime.h"
#include "claw_service_ref.h"
#include "xiaozhi_settings.h"

typedef struct claw_xiaozhi_service *claw_xiaozhi_handle_t;

typedef struct {
    claw_lua_runtime_handle_t lua;
    agent_host_handle_t agent;
    const char *board;
    const char *status_script;
    bool worker_stack_in_psram; /*!< Require an external voice stack and flash auto-suspend for NVS access. */
} claw_xiaozhi_config_t;

typedef struct {
    char state[24];
    char activation_code[32];
    char transport_error[128];
    esp_err_t error;
    uint32_t generation, sent_frames, played_frames, lua_calls, agent_calls;
    bool mqtt_connected; /*!< The service has an open MQTT control connection. */
} claw_xiaozhi_status_t;

/** Application-owned control object. Borrowed dependencies outlive stop and delete. */
esp_err_t claw_xiaozhi_create(const claw_xiaozhi_config_t *config, claw_xiaozhi_handle_t *out);
esp_err_t claw_xiaozhi_apply_settings(claw_xiaozhi_handle_t service, const xiaozhi_settings_t *settings);
claw_service_ref_handle_t claw_xiaozhi_get_ref(claw_xiaozhi_handle_t service);
/** Idempotent admission. Connection, activation and audio work run on the service worker. */
esp_err_t claw_xiaozhi_start_conversation(claw_xiaozhi_handle_t service);
esp_err_t claw_xiaozhi_end_conversation(claw_xiaozhi_handle_t service);
esp_err_t claw_xiaozhi_status(claw_xiaozhi_handle_t service, claw_xiaozhi_status_t *status);
esp_err_t claw_xiaozhi_register_script(claw_xiaozhi_handle_t service, const char *name, const char *description,
                                       const char *path, uint32_t timeout_ms);
/** Close admission and drain within the caller's timeout. A timeout retains the owner for retry. */
esp_err_t claw_xiaozhi_stop(claw_xiaozhi_handle_t service, uint32_t timeout_ms);
esp_err_t claw_xiaozhi_delete(claw_xiaozhi_handle_t service);
