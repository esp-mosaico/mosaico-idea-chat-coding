/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

typedef struct {
    char *pcm;
    size_t bytes, offset;
    int64_t start_us, next_us, end_us, stt_us, reply_us;
    char *stt;
    cJSON *calls;
    bool terminal, cancelled;
} xz_eval_t;

void xz_eval_clear(xz_eval_t *eval);
bool xz_eval_frame(xz_eval_t *eval, int16_t *frame);
bool xz_eval_done(const xz_eval_t *eval);
esp_err_t xz_eval_stt(xz_eval_t *eval, const char *text);
esp_err_t xz_eval_call(xz_eval_t *eval, const cJSON *id, const cJSON *params, char **reply, bool *failed);
esp_err_t xz_eval_snapshot(const xz_eval_t *eval, cJSON *out);
