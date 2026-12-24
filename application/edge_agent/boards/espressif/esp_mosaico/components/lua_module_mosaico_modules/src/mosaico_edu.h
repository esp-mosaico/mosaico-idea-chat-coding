/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "lua.h"
#include "mosaico_module_mgr.h"

#define MOSAICO_EDU_HUB "edu_hub"

// Static firmware allowlist. Missing, unsupported and conflicting boards return NULL.
const char *mosaico_edu_app(const mosaico_module_mgr_info_t *slot);
int mosaico_edu_open(lua_State *L);
