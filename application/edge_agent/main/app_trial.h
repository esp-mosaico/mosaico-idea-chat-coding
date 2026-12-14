/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "llm_settings.h"

typedef struct app_trial_t *app_trial_handle_t;

typedef struct {
    void *ctx;
    bool (*online)(void *ctx);
    esp_err_t (*publish)(void *ctx, const llm_settings_t *settings, const claw_agent_api_config_t *api);
} app_trial_config_t;

// The runtime serializes settings changes and shutdown. Callback context outlives the worker.
esp_err_t app_trial_create(const app_trial_config_t *config, app_trial_handle_t *out);
esp_err_t app_trial_enable(app_trial_handle_t handle, const llm_settings_t *settings, bool at_boot);
void app_trial_pause(app_trial_handle_t handle);
esp_err_t app_trial_delete(app_trial_handle_t handle, uint32_t timeout_ms);
