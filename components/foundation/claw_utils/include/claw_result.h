/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Immutable, reference-counted terminal payload
 *
 *        A reference keeps only the bytes alive, independently of the producer,
 *        job, logs or any referenced file. Publish handles under the owning
 *        service's lock. Readers must hold a reference while accessing the data.
 */
typedef struct claw_result_t *claw_result_handle_t;

/** @brief Encoding of a terminal payload */
typedef enum {
    CLAW_RESULT_VALUE,     /*!< Serialized JSON value */
    CLAW_RESULT_ERROR,     /*!< Serialized JSON error */
    CLAW_RESULT_REFERENCE, /*!< Private JSON file descriptor, subject to file ownership and expiry */
    CLAW_RESULT_TEXT,      /*!< Plain text, never embed as raw JSON */
} claw_result_kind_t;

/**
 * @brief Adopt a terminated string without copying it
 *
 * @param[in] kind Encoding supplied by the trusted producer
 * @param[in] data Unique free()-compatible allocation, consumed even on failure, or NULL
 * @return One owned reference, or NULL for missing data, invalid encoding or allocation failure
 */
claw_result_handle_t claw_result_take(claw_result_kind_t kind, char *data);

/**
 * @brief Acquire a reference from a live handle
 *
 * @param[in] result Owned or safely borrowed handle, or NULL
 * @return The same handle with an additional owned reference, or NULL for NULL
 */
claw_result_handle_t claw_result_retain(claw_result_handle_t result);

/**
 * @brief Release one reference and free the payload on the last release
 *
 * @param[in] result Owned handle, or NULL
 */
void claw_result_release(claw_result_handle_t result);

/**
 * @brief Get the payload encoding
 *
 * @param[in] result Live handle
 * @return Payload encoding
 */
claw_result_kind_t claw_result_kind(claw_result_handle_t result);

/**
 * @brief Borrow the JSON envelope key for a structured payload
 *
 * @param[in] result Live handle
 * @return Static key or NULL for plain text
 */
const char *claw_result_field(claw_result_handle_t result);

/**
 * @brief Borrow the immutable string until the caller releases its reference
 *
 * @param[in] result Live handle
 * @return NUL-terminated payload
 */
const char *claw_result_data(claw_result_handle_t result);

/**
 * @brief Get the length excluding the terminator
 *
 * @param[in] result Live handle
 * @return Payload length in bytes
 */
size_t claw_result_size(claw_result_handle_t result);

#ifdef __cplusplus
}
#endif
