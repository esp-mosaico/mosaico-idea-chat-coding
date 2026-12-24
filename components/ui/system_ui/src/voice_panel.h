/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "display_service.h"
#include "esp_err.h"
#include "font_assets.h"
#include "home_theme.h"
#include "lvgl.h"
#include "system_ui_private.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct system_ui_voice_panel *system_ui_voice_panel_handle_t;
typedef void (*system_ui_voice_notify_cb_t)(void *ctx);

typedef struct {
    bool down, captured, triggered;
    lv_point_t start;
} system_ui_voice_swipe_t;

typedef struct {
    const system_ui_fonts_t *fonts;
    const system_ui_home_theme_t *theme;
    const system_ui_network_snapshot_t *network;
    const system_ui_language_t *language;
    uint32_t width;
    uint32_t height;
    system_ui_voice_notify_cb_t on_visibility_change;
    system_ui_voice_notify_cb_t on_open_request;
    void *host_ctx;
} system_ui_voice_env_t;

typedef struct {
    system_ui_voice_config_t ops;
    system_ui_voice_env_t env;
    system_ui_voice_panel_handle_t panel;
    lv_obj_t *shortcut_btn;
    lv_obj_t *shortcut_label;
    system_ui_voice_phase_t shortcut_phase;
    uint32_t shortcut_ink;
    bool shortcut_bottom;
    system_ui_voice_swipe_t swipe;
    bool active;
} system_ui_voice_t;

#define SYSTEM_UI_BOTTOM_VOICE_MIN_HEIGHT 360

typedef struct {
    bool bottom;
    int32_t width;
    int32_t height;
    int32_t bottom_pad;
    int32_t footer;
    int32_t mic_radius;
    int32_t mic_inset;
} system_ui_voice_shortcut_metrics_t;

static inline system_ui_voice_shortcut_metrics_t system_ui_voice_shortcut_metrics(const system_ui_voice_t *voice)
{
    if (!voice || !voice->ops.open) {
        return (system_ui_voice_shortcut_metrics_t) {
            0
        };
    }
    int32_t w = (int32_t)voice->env.width;
    int32_t h = (int32_t)voice->env.height;
    if (h < SYSTEM_UI_BOTTOM_VOICE_MIN_HEIGHT || w < SYSTEM_UI_HOME_MIN_PANEL_SIDE) {
        return (system_ui_voice_shortcut_metrics_t) {
            0
        };
    }
    int32_t short_side = system_ui_short_side_from(voice->env.width, voice->env.height);
    int32_t btn_h = system_ui_clamp_i32(short_side / 9, 38, 56);
    int32_t btn_w = system_ui_clamp_i32(w * 41 / 100, 152, 224);
    int32_t bottom_pad = system_ui_clamp_i32(h / 30, 12, 24);
    int32_t gap = system_ui_clamp_i32(h / 48, 6, 14);
    int32_t mic_radius = btn_h >= 46 ? 8 : 6;
    return (system_ui_voice_shortcut_metrics_t) {
        .bottom = true,
        .width = btn_w,
        .height = btn_h,
        .bottom_pad = bottom_pad,
        .footer = bottom_pad + btn_h + gap,
        .mic_radius = mic_radius,
        .mic_inset = mic_radius * 3 + 4,
    };
}

void system_ui_voice_init(system_ui_voice_t *voice, const system_ui_voice_config_t *ops,
                          const system_ui_voice_env_t *env);
bool system_ui_voice_is_open(const system_ui_voice_t *voice);
esp_err_t system_ui_voice_shortcut_create_locked(system_ui_voice_t *voice, lv_obj_t *parent,
                                                 int32_t x, int32_t y, int32_t w, int32_t h);
void system_ui_voice_shortcut_style_locked(system_ui_voice_t *voice, const system_ui_home_theme_t *theme,
                                           const system_ui_home_layout_t *layout);
void system_ui_voice_refresh_shortcut_locked(system_ui_voice_t *voice);
void system_ui_voice_set_shortcut_hidden_locked(system_ui_voice_t *voice, bool hidden);
void system_ui_voice_shortcut_reset_locked(system_ui_voice_t *voice);
esp_err_t system_ui_voice_show_locked(system_ui_voice_t *voice, bool toggle);
esp_err_t system_ui_voice_attach_locked(system_ui_voice_t *voice, uint32_t generation);
void system_ui_voice_dismiss_locked(system_ui_voice_t *voice, uint32_t generation);
void system_ui_voice_language_locked(system_ui_voice_t *voice);
void system_ui_voice_delete_locked(system_ui_voice_t *voice);
void system_ui_voice_scene_changed_locked(system_ui_voice_t *voice, bool raw);
bool system_ui_voice_filter_touch(const display_service_touch_snapshot_t *snapshot, void *ctx);

#ifdef __cplusplus
}
#endif
