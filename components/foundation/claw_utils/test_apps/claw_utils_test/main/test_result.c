/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "claw_result.h"
#include "unity.h"

TEST_CASE("immutable results adopt storage and survive independent releases", "[claw_utils]")
{
    static const char *const fields[] = {"value", "error", "result_ref", NULL};
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        char *bytes = strdup("{\"n\":1}");
        TEST_ASSERT_NOT_NULL(bytes);
        claw_result_handle_t producer = claw_result_take((claw_result_kind_t)i, bytes);
        TEST_ASSERT_NOT_NULL(producer);
        claw_result_handle_t consumer = claw_result_retain(producer);
        claw_result_release(producer);
        TEST_ASSERT_EQUAL_PTR(bytes, claw_result_data(consumer));
        TEST_ASSERT_EQUAL(strlen(bytes), claw_result_size(consumer));
        TEST_ASSERT_EQUAL(i, claw_result_kind(consumer));
        TEST_ASSERT_EQUAL_STRING(fields[i], claw_result_field(consumer));
        claw_result_release(consumer);
    }
    TEST_ASSERT_NULL(claw_result_take(CLAW_RESULT_TEXT, NULL));
    TEST_ASSERT_NULL(claw_result_retain(NULL));
    claw_result_release(NULL);
}
