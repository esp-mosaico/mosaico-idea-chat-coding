/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "system_ui_settings.h"

#include <string.h>

#define UI_LANGUAGE_ZH "zh-cn"
#define UI_LANGUAGE_EN "en"
#define SETTINGS_CONFIG_TYPE system_ui_settings_t
#define SETTINGS_FIELD SETTINGS_DEFINE_FIELD
static const settings_field_t fields[] = {
#include "system_ui_settings.def"
};
#undef SETTINGS_FIELD

static esp_err_t validate(const void *value, const char **message)
{
    const system_ui_settings_t *settings = value;
    if (!settings->ui_language[0]) {
        if (message) {
            *message = "A display language is required";
        }
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

const settings_schema_t system_ui_settings_schema = SETTINGS_SCHEMA("system_ui", "cfg_system_ui", system_ui_settings_t, fields, validate);

system_ui_language_t system_ui_settings_language(const system_ui_settings_t *settings)
{
    return strcmp(settings->ui_language, UI_LANGUAGE_EN) == 0 ? SYSTEM_UI_LANGUAGE_EN : SYSTEM_UI_LANGUAGE_ZH_CN;
}
