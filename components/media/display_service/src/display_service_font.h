// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

// Owned by the display instance. All references are held by live display clients.
typedef struct {
    char *path;
    uint8_t *bytes;
    size_t size;
    size_t refs;
} display_service_font_t;

display_service_font_t *display_service_font_slot_locked(void);
