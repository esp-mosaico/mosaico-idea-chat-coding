/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOBSTER_SURFACE_WIDTH 160
#define LOBSTER_SURFACE_HEIGHT 152
#define LOBSTER_SURFACE_PIXELS (LOBSTER_SURFACE_WIDTH * LOBSTER_SURFACE_HEIGHT)
#define LOBSTER_BAND_HEIGHT 32
#define LOBSTER_BAND_COUNT ((LOBSTER_SURFACE_HEIGHT + LOBSTER_BAND_HEIGHT - 1) / LOBSTER_BAND_HEIGHT)
#define LOBSTER_CROP_X 44
#define LOBSTER_CROP_Y 16

typedef enum {
    LOBSTER_IDLE,
    LOBSTER_HELLO,
    LOBSTER_WORK,
    LOBSTER_HAPPY,
    LOBSTER_POSE_COUNT,
} lobster_pose_t;

typedef struct lobster_scene lobster_scene_t;

/* Half-open native pixel bounds. An empty band has right == 0. */
typedef struct {
    int left, top, right, bottom;
} lobster_bounds_t;

typedef struct {
    lobster_bounds_t bands[LOBSTER_BAND_COUNT];
} lobster_footprint_t;

/* The caller owns the native-endian RGB565 buffer and serializes rendering. */
lobster_scene_t *lobster_scene_create(void);
void lobster_scene_destroy(lobster_scene_t *scene);
const lobster_footprint_t *lobster_scene_footprint(const lobster_scene_t *scene);
bool lobster_scene_render(lobster_scene_t *scene, uint16_t *pixels, size_t count,
                          lobster_pose_t state, float seconds);
