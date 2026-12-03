/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "settings_schema.h"

#define XIAOZHI_URL_BYTES 384
typedef struct {
#define SETTINGS_FIELD SETTINGS_DECLARE_FIELD
#include "xiaozhi_settings.def"
#undef SETTINGS_FIELD
} xiaozhi_settings_t;

extern const settings_schema_t xiaozhi_settings_schema;
