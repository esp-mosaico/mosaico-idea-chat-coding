/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "claw_xiaozhi_service.h"
#include "claw_im_public_sessions.h"
#include "claw_im_gateway.h"

typedef struct app_voice *app_voice_handle_t;

typedef struct {
    claw_im_gateway_handle_t gateway;
    claw_im_session_handle_t sessions;
    claw_im_catalog_handle_t catalog;
    agent_host_handle_t agent;
} app_voice_config_t;

// The host owns this bridge through voice, router and agent drain.
esp_err_t app_voice_create(const app_voice_config_t *config, app_voice_handle_t *out);
claw_voice_channel_t app_voice_channel(app_voice_handle_t handle);
esp_err_t app_voice_delete(app_voice_handle_t handle);
esp_err_t app_voice_input(app_voice_handle_t handle, const claw_execution_context_t *ctx,
                          const char *text, const agent_host_input_control_t *control);
bool app_voice_event(app_voice_handle_t handle, const agent_host_event_t *view, const char *outbound_id);
void app_voice_route_finished(app_voice_handle_t handle, const claw_event_t *event, esp_err_t err);
