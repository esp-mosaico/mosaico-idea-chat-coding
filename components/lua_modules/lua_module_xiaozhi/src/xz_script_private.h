/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include "xz_script_registry.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "claw_lua_runtime.h"

struct xz_script_registry {
    // The binary gate serializes commits and pinned reads. Never hold mutex across I/O.
    SemaphoreHandle_t script_writer, mutex;
    char *script_store_dir;
    size_t max_script_bytes;
    uint32_t catalogue_generation;
    xz_script_t **scripts;
    size_t script_count, script_capacity, script_bytes, next_store_slot;
    bool (*reserved)(void *ctx, const char *name, bool restoring);
    esp_err_t (*measure)(const xz_script_t *script, size_t *bytes);
    void (*changed)(void *ctx);
    void *ctx;
};

esp_err_t xz_script_restore(xz_scripts_t s, const char *name, const char *description,
                            size_t offset, size_t bytes, uint32_t timeout_ms, const xz_parameters_t *params, size_t slot, uint32_t revision);
esp_err_t xz_store_save(xz_scripts_t s, xz_script_t *script, const char *source);
esp_err_t xz_store_read(xz_scripts_t s, const xz_script_t *script, char **source);
esp_err_t xz_store_remove(xz_scripts_t s, size_t slot);
esp_err_t xz_store_load(xz_scripts_t s);
