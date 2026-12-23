/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "app_config.h"
#include "claw_app_service.h"
#include "lua_module_im.h"

// Bind the device login policy and settings backend for the lifetime of the Lua runtime.
lua_module_im_wechat_t app_wechat_bind(claw_im_host_handle_t host, claw_app_service_handle_t apps,
                                       app_config_handle_t settings);
