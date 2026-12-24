/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cJSON.h"

static inline bool xz_uint(const cJSON *number, uint32_t min, uint32_t *out)
{
    if (!cJSON_IsNumber(number) || !(number->valuedouble >= min && number->valuedouble <= UINT32_MAX) ||
            (uint32_t)number->valuedouble != number->valuedouble) {
        return false;
    }
    *out = (uint32_t)number->valuedouble;
    return true;
}

static inline const char *xz_string(const cJSON *object, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
}
