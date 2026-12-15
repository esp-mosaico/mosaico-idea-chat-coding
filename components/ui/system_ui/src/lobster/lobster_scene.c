/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lobster_scene.h"
#include "lobster_raster.h"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
#include "../christmas.h"
#endif

#include <math.h>
#include <stdlib.h>

#define TAU 6.28318530718f

struct lobster_scene {
    lobster_raster_t raster;
};
typedef struct {
    float y, tilt, sx, sy, far, near, head, mid, tip;
    float antenna_l, antenna_r, gaze_x, gaze_y, eye, feet, near_x, near_y, sparkle;
} pose_t;

static float wave(float t, float period, float phase)
{
    return sinf(t * TAU / period + phase);
}

static float limit(float x, float lo, float hi)
{
    return fminf(hi, fmaxf(lo, x));
}

static pose_t pose(lobster_pose_t state, float t)
{
    pose_t p = {
        .y = wave(t, 3.4f, 0) * 6, .tilt = wave(t, 6, 0) * 0.6f,
        .sx = 1 + wave(t, 3.4f, 0) * 0.008f, .sy = 1 + wave(t, 3.4f, 0) * 0.012f,
                                      .far = wave(t, 4.2f, 0.5f) * 2, .near = wave(t, 4.6f, 1.7f) * 2,
                                      .head = wave(t, 3.4f, 0.2f) * 1.5f, .mid = wave(t, 3.4f, -0.1f) * 2.2f,
                                      .tip = wave(t, 3.4f, -0.5f) * 3,
                                      .antenna_l = wave(t, 3.1f, 0) * 2.6f, .antenna_r = wave(t, 3.8f, 1.1f) * 2.8f,
                                      .gaze_x = -2, .eye = 1,
    };
    switch (state) {
    case LOBSTER_HELLO: {
        float amount = t < 0.25f ? t / 0.25f : t < 1.5f ? 1 : limit((1.9f - t) / 0.4f, 0, 1);
        p.near = amount * (43 + 13 * wave(t, 0.5f, 0));
        p.near_y = -15 * amount;
        p.far = 5 * amount;
        p.tilt -= 4 * amount;
        p.tip += amount * 7 * wave(t, 0.8f, 0);
        p.gaze_x = 4;
        break;
    }
    case LOBSTER_WORK:
        p.tilt = -6;
        p.y = wave(t, 0.55f, 0) * 10;
        p.far = wave(t, 0.95f, 0) * 10 + 3;
        p.near = wave(t, 0.95f, 3.14159f) * 12 + 8;
        p.feet = 1;
        p.head = wave(t, 1.1f, 0) * 3;
        p.mid = wave(t, 1.1f, -0.3f) * 4;
        p.tip = wave(t, 1.1f, -0.6f) * 7;
        p.eye = 0.87f;
        p.gaze_x = -7;
        p.gaze_y = 6;
        break;
    case LOBSTER_HAPPY:
        if (t < 0.18f) {
            float a = sinf(t / 0.18f * TAU / 4);
            p.y = a * 28;
            p.sx = 1 + 0.045f * a;
            p.sy = 1 - 0.065f * a;
        } else if (t < 1.35f) {
            float q = (t - 0.18f) / 1.17f, a = sinf(q * TAU / 2);
            p.y = -118 * a;
            p.near = 52 * a;
            p.far = 25 * a;
            p.tip = 15 * sinf(q * TAU);
            p.sx = 1 - 0.025f * a;
            p.sy = 1 + 0.04f * a;
            p.eye = 1 - 0.45f * a;
            p.sparkle = a;
        } else if (t < 1.75f) {
            float a = sinf((t - 1.35f) / 0.4f * TAU / 2);
            p.y = a * 18;
            p.sx = 1 + a * 0.035f;
            p.sy = 1 - a * 0.04f;
        }
        break;
    default: break;
    }
    float blink = fmodf(t + 0.9f, 4.9f);
    if (blink < 0.16f) {
        p.eye *= 1 - sinf(blink / 0.16f * TAU / 2) * 0.96f;
    }
    return p;
}

static lobster_matrix_t part(lobster_matrix_t parent, float x, float y, float angle, float dx, float dy)
{
    return lobster_compose(parent, lobster_matrix(x, y, angle, dx, dy, 1, 1));
}

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
// Hat outlines use the same quarter-unit coordinates as the body meshes.
static void draw_hat(lobster_raster_t *r, lobster_matrix_t world)
{
    static const int16_t crown[] = {
        1944, 2672, 2064, 2520, 2230, 2240, 2380, 2010, 2550, 1830, 2740, 1692,
        2992, 1592, 3256, 1552, 3520, 1580, 3750, 1656, 3960, 1788, 4130, 1960,
        4260, 2160, 4340, 2380, 4380, 2628, 3640, 2460, 2748, 2716, 2812, 2184,
        2632, 2288, 2480, 2440, 2320, 2584, 2184, 2672, 2040, 2712,
    };
    static const int16_t fold[] = {
        2004, 2644, 2200, 2512, 2460, 2220, 2640, 2060, 2784, 1996, 2908, 1956,
        2832, 2112, 2790, 2290, 2740, 2220, 2640, 2264, 2400, 2510, 2200, 2640,
    };
    static const lobster_mesh_t hat = {crown, sizeof(crown) / (2 * sizeof(crown[0]))};
    static const lobster_mesh_t crease = {fold, sizeof(fold) / (2 * sizeof(fold[0]))};
    static const int16_t trim[][2] = {
        {695, 677}, {752, 642}, {815, 633}, {880, 622}, {946, 631}, {1012, 634}, {1070, 663},
    };
    const uint16_t cream = lobster_rgb(255, 244, 223);
    lobster_raster_mesh(r, &hat, world, lobster_rgb(204, 16, 50), lobster_rgb(81, 30, 30), 0.7f, 256);
    lobster_raster_mesh(r, &crease, world, lobster_rgb(166, 12, 41), 0, 0, 256);
    for (size_t i = 0; i < sizeof(trim) / sizeof(trim[0]); ++i) {
        lobster_raster_ellipse(r, world, trim[i][0], trim[i][1], 56, 58, cream, 0, 0, 256);
    }
    lobster_raster_ellipse(r, world, 488, 644, 65, 65, cream, 0, 0, 256);
}
#endif

static void draw_character(lobster_raster_t *r, lobster_pose_t state, float t)
{
    const float ui = 0.5f;
    uint16_t body = lobster_rgb(255, 64, 46), red = lobster_rgb(253, 43, 39);
    uint16_t outline = lobster_rgb(81, 30, 30), warm = lobster_rgb(255, 159, 49);
    uint16_t white = lobster_rgb(255, 255, 255);
    uint16_t ink = lobster_rgb(27, 27, 27);
    pose_t p = pose(state, t);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    // Leave headroom for the hat at the apex and keep the shadow in the crop.
    if (p.y < 0 && state == LOBSTER_HAPPY) {
        p.y *= 0.8f;
    }
    const float scale = 0.118f;
    lobster_matrix_t base = {scale, 0, 0, scale, -30, -28};
    const uint16_t shadow = lobster_rgb(11, 69, 67);
    const unsigned shadow_opacity = 256;
#else
    // Crop the 240×240 reference scene around all four poses before 2× display.
    const float scale = 0.24f * ui;
    lobster_matrix_t base = {
        scale, 0, 0, scale, 26.4f * ui - LOBSTER_CROP_X, -32 * ui - LOBSTER_CROP_Y
    };
    const uint16_t shadow = body;
    const unsigned shadow_opacity = 28;
#endif
    lobster_matrix_t world = lobster_compose(base, lobster_matrix(905, 970, p.tilt, 0, p.y, p.sx, p.sy));
    lobster_raster_ellipse(r, base, 905, 1460, 270 + fminf(p.y, 0) * 0.35f, 20,
                           shadow, 0, 0, shadow_opacity);
    lobster_matrix_t tip = part(world, 1245, 568, p.tip, 0, 0);
    lobster_raster_mesh(r, &lobster_tail_tip, tip, body, outline, 1.4f * ui, 256);
    lobster_raster_mesh(r, &lobster_stripe_0, tip, lobster_rgb(230, 0, 44), 0, 0, 256);
    lobster_raster_mesh(r, &lobster_stripe_1, tip, lobster_rgb(230, 0, 44), 0, 0, 256);
    lobster_raster_mesh(r, &lobster_tail_head, part(world, 1110, 860, p.head, 0, 0), red, outline, 0.8f * ui, 256);
    lobster_raster_mesh(r, &lobster_tail_mid, part(world, 1200, 780, p.mid, 0, 0), red, outline, 0.8f * ui, 256);
    lobster_raster_mesh(r, &lobster_far_claw, part(world, 645, 965, p.far, 0, 0), red, outline, 1.4f * ui, 256);
    const float foot_x[3] = {1145.28f, 1192.56f, 1213.04f};
    const float foot_y[3] = {1143.86f, 1086.3f, 1015.82f};
    for (unsigned i = 0; i < 3; ++i) {
        float dy = p.feet * wave(t, 0.55f, i * 2.1f) * 13;
        lobster_raster_ellipse(r, world, foot_x[i], foot_y[i] + dy, 27.29f, 27.29f, red, outline, 1.4f * ui, 256);
    }
    lobster_raster_ellipse(r, world, 905.71f, 940.82f, 271.17f, 271.17f, body, outline, 1.4f * ui, 256);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    draw_hat(r, world);
#endif
    lobster_raster_mesh(r, &lobster_antenna_left, part(world, 769, 763, p.antenna_l, 0, 0), warm, outline, 1.4f * ui, 256);
    lobster_raster_mesh(r, &lobster_antenna_right, part(world, 916, 767, p.antenna_r, 0, 0), warm, outline, 1.4f * ui, 256);
    for (unsigned i = 0; i < 2; ++i) {
        float x = i ? 889.33f : 729.97f, y = 774.56f;
        lobster_matrix_t eyes = lobster_compose(world, lobster_matrix(x, y, 0, 0, 0, 1, fmaxf(p.eye, 0.04f)));
        lobster_raster_ellipse(r, eyes, x, y, 61.13f, 88.09f, white, 0, 0, 256);
        lobster_raster_ellipse(r, eyes, x + p.gaze_x, y + p.gaze_y, 48.0f, 72.0f, ink, 0, 0, 256);
        lobster_raster_ellipse(r, eyes, x + p.gaze_x - 28, y + p.gaze_y - 34, 12, 12, white, 0, 0, 256);
    }
    lobster_raster_mesh(r, &lobster_near_claw, part(world, 990, 1110, p.near, p.near_x, p.near_y), red, outline, 1.4f * ui, 256);
    if (p.sparkle > 0.15f) {
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
        const uint16_t accent = lobster_rgb(255, 189, 73);
#else
        const uint16_t accent = outline;
#endif
        for (unsigned i = 0; i < 10; ++i) {
            float angle = i * TAU / 10, radius = 325 + p.sparkle * 160;
            lobster_raster_ellipse(r, base, 905 + cosf(angle) * radius, 860 + sinf(angle) * radius,
                                   7 + i % 3 * 3, 7 + i % 3 * 3, i % 2 ? warm : accent, 0, 0,
                                   (unsigned)((p.sparkle - 0.15f) * 190));
        }
    }
}

lobster_scene_t *lobster_scene_create(void)
{
    lobster_scene_t *scene = calloc(1, sizeof(*scene));
    if (scene) {
        scene->raster.width = LOBSTER_SURFACE_WIDTH;
        scene->raster.height = LOBSTER_SURFACE_HEIGHT;
    }
    return scene;
}

void lobster_scene_destroy(lobster_scene_t *scene)
{
    free(scene);
}

const lobster_footprint_t *lobster_scene_footprint(const lobster_scene_t *scene)
{
    return &scene->raster.footprint;
}

bool lobster_scene_render(lobster_scene_t *scene, uint16_t *pixels, size_t count,
                          lobster_pose_t state, float seconds)
{
    if (!scene || !pixels || count < LOBSTER_SURFACE_PIXELS ||
            (unsigned)state >= LOBSTER_POSE_COUNT ||
            !isfinite(seconds) || seconds < 0) {
        return false;
    }

    lobster_raster_t *r = &scene->raster;
    r->pixels = pixels;
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    lobster_raster_clear(r, lobster_rgb(CHRISTMAS_PINE >> 16, (CHRISTMAS_PINE >> 8) & 255, CHRISTMAS_PINE & 255));
#else
    lobster_raster_clear(r, 0);
#endif
    draw_character(r, state, seconds);
    return true;
}
