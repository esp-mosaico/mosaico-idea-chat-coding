/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct system_ui_voice_key *system_ui_voice_key_handle_t;
typedef void (*system_ui_voice_key_cb_t)(void *ctx);

esp_err_t system_ui_voice_key_init(system_ui_voice_key_handle_t *out, system_ui_voice_key_cb_t on_click, void *ctx);
esp_err_t system_ui_voice_key_deinit(system_ui_voice_key_handle_t *handle, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
