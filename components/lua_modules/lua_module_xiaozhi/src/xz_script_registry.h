/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"
#include "esp_err.h"

#define XZ_ERR_SCRIPTS_BUSY ((esp_err_t)0x7e13)
#define XZ_ERR_INDEX_FULL ((esp_err_t)0x7e10)
#define XZ_ERR_TOOL_TOO_LARGE ((esp_err_t)0x7e11)
#define XZ_ERR_STORAGE_FULL ((esp_err_t)0x7e12)
#define XZ_STATUS_TOOL "read_device_status"
#define XZ_TOOL_NAME 64
#define XZ_TOOL_TIMEOUT_MS 15000
#define XZ_TOOL_MAX_TIMEOUT_MS 120000
#define XZ_PARAM_LIMIT 6

typedef struct xz_script_registry *xz_scripts_t;

typedef struct {
    char name[32], type[sizeof("boolean")], description[96];
    bool required;
} xz_parameter_t;

typedef struct {
    bool async, untyped;
    size_t count;
    xz_parameter_t fields[XZ_PARAM_LIMIT];
} xz_parameters_t;

typedef struct {
    char name[XZ_TOOL_NAME], description[160];
    char *path; // Owned only by the built-in status tool.
    uint32_t timeout_ms;
    bool strict;
    atomic_uint refs;
    size_t source_offset, source_bytes; // Byte range in the private record for this revision.
    uint32_t revision;
    size_t slot, schema_bytes;
    bool async;
    size_t parameter_count;
    xz_parameter_t fields[];
} xz_script_t;

// The owner supplies the naming and wire-size policy, fixed for the registry lifetime.
typedef struct {
    const char *directory;
    size_t max_bytes;
    const char *builtin_path;
    bool (*reserved)(void *ctx, const char *name, bool restoring);
    esp_err_t (*measure)(const xz_script_t *script, size_t *bytes);
    void (*changed)(void *ctx);
    void *ctx;
} xz_script_config_t;

esp_err_t xz_scripts_create(const xz_script_config_t *cfg, xz_scripts_t *out);
// Call after management operations and admitted reads have drained.
void xz_scripts_free(xz_scripts_t s);
size_t xz_script_limit(xz_scripts_t s);
uint32_t xz_scripts_generation(xz_scripts_t s);
// Visit immutable records under the index lock. No I/O or re-entry from the visitor.
// ESP_ERR_NOT_FINISHED leaves the current entry for the next page.
typedef esp_err_t (*xz_visit_fn)(void *ctx, const xz_script_t *script);
esp_err_t xz_scripts_page(xz_scripts_t s, const char *cursor, cJSON *result, const char *next_key,
                          xz_visit_fn visit, void *ctx);
// Pin the exact validated revision without waiting for storage. The reader borrows
// the source only for the callback. There is no callback on failed admission.
typedef void (*xz_source_fn)(void *ctx, esp_err_t err, const char *source);
esp_err_t xz_script_read_async(xz_scripts_t s, xz_script_t *script, xz_source_fn ready, void *ctx);
esp_err_t xz_script_publish(xz_scripts_t s, const char *name, const char *description,
                            const char *source, uint32_t timeout_ms, const xz_parameters_t *params, uint32_t *revision);
xz_script_t *xz_script_acquire(xz_scripts_t s, const char *name);
void xz_script_release(xz_script_t *script);
bool xz_parameters_accept(const xz_parameters_t *params, const cJSON *args);
esp_err_t xz_script_list(xz_scripts_t s, const char *cursor, cJSON *result);
esp_err_t xz_script_unpublish(xz_scripts_t s, const char *name);
bool xz_script_accepts(const xz_script_t *script, const cJSON *args);
