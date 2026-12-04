/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#define xSemaphoreCreateBinary() xSemaphoreCreateCounting(1, 0)
#define heap_caps_calloc(n, size, caps) calloc(n, size)
#define heap_caps_calloc_prefer(n, size, ...) calloc(n, size)

// Network and audio worker sections are not linked in the host harness.
typedef enum { WIFI_PS_NONE } wifi_ps_type_t;
struct esp_netif_obj;
int esp_netif_is_netif_up(struct esp_netif_obj *interface);
int esp_wifi_get_ps(wifi_ps_type_t *ps);
int esp_wifi_set_ps(wifi_ps_type_t ps);
