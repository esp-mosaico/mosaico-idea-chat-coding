/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

typedef struct display_service_co5300_te *display_service_co5300_te_t;

esp_err_t display_service_co5300_te_create(int gpio, int height, display_service_co5300_te_t *out);
void display_service_co5300_te_delete(display_service_co5300_te_t te);
void display_service_co5300_te_begin_frame(display_service_co5300_te_t te);
esp_err_t display_service_co5300_te_wait(display_service_co5300_te_t te, int y_start, int y_end, size_t bytes);
