/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "settings_schema.h"
#include "system_ui_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Persisted display preferences */
typedef struct {
#define SETTINGS_FIELD SETTINGS_DECLARE_FIELD
#include "system_ui_settings.def"
#undef SETTINGS_FIELD
} system_ui_settings_t;

/** @brief Settings schema for the system display */
extern const settings_schema_t system_ui_settings_schema;

/**
 * @brief Decode a stored language, defaulting to Simplified Chinese
 *
 * @param[in] settings  Non-NULL display preferences
 * @return Selected language
 */
system_ui_language_t system_ui_settings_language(const system_ui_settings_t *settings);

#ifdef __cplusplus
}
#endif
