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

/** Resolve a one-shot public target, or open/create the chat's selected persistent session. */
esp_err_t claw_im_public_session_prepare(const claw_im_public_sessions_t *s, uint32_t target, const char *prompt,
                                         claw_im_session_info_t *info);

/** List, select or create public sessions. Caller owns the returned JSON. */
esp_err_t claw_im_public_session_command(const claw_im_public_sessions_t *s, const cJSON *args, cJSON **out);
