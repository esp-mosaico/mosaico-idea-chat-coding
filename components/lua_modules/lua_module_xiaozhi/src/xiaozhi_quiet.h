/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdlib.h>
#include "xiaozhi_internal.h"

#define XZ_INPUT_SAMPLES (XZ_INPUT_HZ * XZ_FRAME_MS / 1000)
#define XZ_QUIET_FRAMES ((1200 + XZ_FRAME_MS - 1) / XZ_FRAME_MS)
#define XZ_QUIET_FLOOR 256  // About -42 dBFS.
#define XZ_QUIET_CEILING 1536
#define XZ_QUIET_RATIO 2    // Up to 6 dB of variation in steady ambient noise.

typedef struct {
    uint16_t levels[XZ_QUIET_FRAMES];
    unsigned next, count;
} xz_quiet_t;

// Local activity estimate for scheduling a hint. Discard DC bias and require a
// full window of low or steady input after each return to listening.
static inline bool xz_quiet_frame(xz_quiet_t *q, const int16_t *pcm)
{
    int32_t sum = 0, deviation = 0;
    for (size_t i = 0; i < XZ_INPUT_SAMPLES; ++i) {
        sum += pcm[i];
    }
    int32_t dc = sum / XZ_INPUT_SAMPLES;
    for (size_t i = 0; i < XZ_INPUT_SAMPLES; ++i) {
        deviation += abs(pcm[i] - dc);
    }
    q->levels[q->next] = deviation / XZ_INPUT_SAMPLES;
    q->next = (q->next + 1) % XZ_QUIET_FRAMES;
    if (q->count < XZ_QUIET_FRAMES && ++q->count < XZ_QUIET_FRAMES) {
        return false;
    }
    unsigned low = UINT16_MAX, high = 0;
    for (size_t i = 0; i < XZ_QUIET_FRAMES; ++i) {
        unsigned level = q->levels[i];
        if (level < low) {
            low = level;
        }
        if (level > high) {
            high = level;
        }
    }
    return high < XZ_QUIET_FLOOR || (high < XZ_QUIET_CEILING && high <= low * XZ_QUIET_RATIO);
}
