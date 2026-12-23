// SPDX-License-Identifier: Apache-2.0
#include "display_service_font.h"

#include <stdlib.h>
#include <string.h>

#include "display_service.h"

bool display_service_share_font_locked(const char *path, uint8_t *bytes, size_t size)
{
    display_service_font_t *font = display_service_font_slot_locked();
    if (!path || !path[0] || !bytes || !size || font->refs) {
        return false;
    }
    font->path = strdup(path);
    if (!font->path) {
        return false;
    }
    font->bytes = bytes;
    font->size = size;
    font->refs = 1;
    return true;
}

const uint8_t *display_service_acquire_font_locked(const char *path, size_t *size)
{
    display_service_font_t *font = display_service_font_slot_locked();
    if (!path || !size || !font->refs || strcmp(font->path, path) != 0) {
        return NULL;
    }
    ++font->refs;
    *size = font->size;
    return font->bytes;
}

void display_service_release_font_locked(const uint8_t *bytes)
{
    display_service_font_t *font = display_service_font_slot_locked();
    if (bytes && font->bytes == bytes && --font->refs == 0) {
        free(font->bytes);
        free(font->path);
        *font = (display_service_font_t) {
            0
        };
    }
}
