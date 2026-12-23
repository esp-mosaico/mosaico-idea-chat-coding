/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "system_ui_types.h"

// Serialized on the UI event task. Only this adapter handles device QR credentials.
void app_wechat_update(void *ctx, system_ui_wechat_action_t action, system_ui_wechat_view_t *view);
