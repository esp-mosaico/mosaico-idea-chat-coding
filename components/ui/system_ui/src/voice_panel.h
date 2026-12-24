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

void system_ui_voice_init(system_ui_voice_t *voice, const system_ui_voice_config_t *ops,
                          const system_ui_voice_env_t *env);
bool system_ui_voice_is_open(const system_ui_voice_t *voice);
esp_err_t system_ui_voice_shortcut_create_locked(system_ui_voice_t *voice, lv_obj_t *parent,
                                                 int32_t x, int32_t y, int32_t w, int32_t h);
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
