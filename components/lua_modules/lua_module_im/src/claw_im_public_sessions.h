/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "claw_im_session.h"
#include "claw_im_catalog.h"

/** Borrowed public catalog and persistent chat binding. The host supplies the channel and chat. */
typedef struct {
    agent_host_handle_t agent;
    claw_im_session_handle_t sessions;
    claw_im_catalog_handle_t catalog;
    const char *channel;
    const char *chat;
} claw_im_public_sessions_t;

/** Owned by the channel worker from prepare until finish. */
typedef struct {
    claw_im_session_info_t info;
    uint32_t previous;
    bool created;
} claw_im_public_input_t;

/** Resolve and open a private-to-the-caller reservation. No catalog changes or chat binding yet. */
esp_err_t claw_im_public_session_prepare(const claw_im_public_sessions_t *s, uint32_t target, claw_im_public_input_t *input);

/** Commit catalog and binding only on actor acceptance. Otherwise discard an unused reservation. */
esp_err_t claw_im_public_session_finish(const claw_im_public_sessions_t *s, claw_im_public_input_t *input,
                                        const char *prompt, bool accepted);

/** List, select or create public sessions. Caller owns the returned JSON. */
esp_err_t claw_im_public_session_command(const claw_im_public_sessions_t *s, const cJSON *args, cJSON **out);
