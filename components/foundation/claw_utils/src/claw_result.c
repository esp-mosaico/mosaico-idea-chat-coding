/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "claw_result.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct claw_result_t {
    atomic_uint refs;
    claw_result_kind_t kind;
    size_t length;
    char *data;
};

claw_result_handle_t claw_result_take(claw_result_kind_t kind, char *data)
{
    if (!data || (unsigned)kind > CLAW_RESULT_TEXT) {
        free(data);
        return NULL;
    }
    claw_result_handle_t result = malloc(sizeof(*result));
    if (!result) {
        free(data);
        return NULL;
    }
    atomic_init(&result->refs, 1);
    result->kind = kind;
    result->length = strlen(data);
    result->data = data;
    return result;
}

claw_result_handle_t claw_result_retain(claw_result_handle_t result)
{
    if (result) {
        atomic_fetch_add_explicit(&result->refs, 1, memory_order_relaxed);
    }
    return result;
}

void claw_result_release(claw_result_handle_t result)
{
    if (result && atomic_fetch_sub_explicit(&result->refs, 1, memory_order_acq_rel) == 1) {
        free(result->data);
        free(result);
    }
}

claw_result_kind_t claw_result_kind(claw_result_handle_t result)
{
    return result->kind;
}

const char *claw_result_field(claw_result_handle_t result)
{
    static const char *const fields[] = {
        [CLAW_RESULT_VALUE] = "value", [CLAW_RESULT_ERROR] = "error",
        [CLAW_RESULT_REFERENCE] = "result_ref", [CLAW_RESULT_TEXT] = NULL
    };
    return fields[result->kind];
}

const char *claw_result_data(claw_result_handle_t result)
{
    return result->data;
}

size_t claw_result_size(claw_result_handle_t result)
{
    return result->length;
}
