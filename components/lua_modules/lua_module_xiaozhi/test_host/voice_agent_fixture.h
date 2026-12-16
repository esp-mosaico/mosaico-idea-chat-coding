/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdatomic.h>
#include "app_voice.h"

// Real IM catalog and gateway with an in-memory Agent and a single chat binding.
struct agent_host_t {
    app_voice_handle_t voice;
    claw_im_gateway_handle_t gateway;
    claw_event_router_handle_t router;
    atomic_uint workers;
    atomic_bool wait, lose_cancel, delay_cancel;
    atomic_bool hold_admission, admission_started;
    atomic_uint created, deleted, private_id, submitted, cancelled;
};

struct claw_im_session_t {
    atomic_uint selected;
};

void voice_fixture_routes(claw_event_router_config_t *config, agent_host_handle_t host);
void host_advance_time(int64_t us);
esp_err_t voice_fixture_inbound(const claw_im_gateway_inbound_event_t *msg, void *arg);
