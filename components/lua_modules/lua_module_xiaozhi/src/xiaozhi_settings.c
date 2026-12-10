/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_settings.h"
#include "sdkconfig.h"
#include <limits.h>
#include <string.h>

#if CONFIG_APP_XIAOZHI_WAKE_WORD
#define XIAOZHI_DEFAULT_WAKE_ENABLED "true"
#else
#define XIAOZHI_DEFAULT_WAKE_ENABLED "false"
#endif

#define SETTINGS_CONFIG_TYPE xiaozhi_settings_t
#define SETTINGS_FIELD SETTINGS_DEFINE_FIELD
static const settings_field_t fields[] = {
#include "xiaozhi_settings.def"
};
#undef SETTINGS_FIELD

static esp_err_t validate(const void *value, const char **message)
{
    const xiaozhi_settings_t *settings = value;
    const char *url = settings->xiaozhi_ota_url;
    size_t prefix = !strncmp(url, "https://", 8) ? 8 : !strncmp(url, "http://", 7) ? 7 : 0;
    if (!prefix || !url[prefix] || url[prefix] == '/' || strpbrk(url, " \t\r\n#?@")) {
        if (message) {
            *message = "Xiaozhi bootstrap URL requires an HTTP(S) host and path";
        }
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

const settings_schema_t xiaozhi_settings_schema = SETTINGS_SCHEMA("xiaozhi", "cfg_xiaozhi", xiaozhi_settings_t, fields, validate);
