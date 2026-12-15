/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "system_ui_private.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "display_service.h"
#include "esp_check.h"
#include "esp_log.h"

#define SYSTEM_UI_HOME_CLOCK_CENTER_PCT 45
#define SYSTEM_UI_HOME_DATE_Y_PCT 56
#define SYSTEM_UI_HOME_COMPACT_TIME_WIDTH 104
#define SYSTEM_UI_HOME_VOICE_WIDE_WIDTH 360
#define SYSTEM_UI_HOME_VOICE_NARROW_WIDTH 300
#define SYSTEM_UI_HOME_COMPACT_DATE_WIDTH 168
#define SYSTEM_UI_HOME_COMPACT_TIME_X (-86)
#define SYSTEM_UI_HOME_COMPACT_DATE_X 50
#define SYSTEM_UI_HOME_COMPACT_CLOCK_HEIGHT 34
#define SYSTEM_UI_HOME_INLINE_TIME_MIN_WIDTH 240
#define SYSTEM_UI_HOME_INLINE_TIME_MAX_HEIGHT 320

typedef struct {
    int32_t pad;
    int32_t header_y;
    int32_t status_h;
    int32_t clock_y;
    int32_t clock_w;
    int32_t clock_h;
    int32_t date_y;
} system_ui_home_layout_t;

static system_ui_home_layout_t system_ui_home_layout(void)
{
    int32_t width = (int32_t)s_ui.width;
    int32_t height = (int32_t)s_ui.height;
    int32_t short_side = system_ui_short_side_from(s_ui.width, s_ui.height);
    int32_t header_y = system_ui_clamp_i32(short_side / 22, 10, 20);
    int32_t status_h = system_ui_clamp_i32(short_side / 9, 28, 42);
    int32_t clock_h = system_ui_clamp_i32(height * 30 / 100, 68, 118);
    int32_t clock_w = system_ui_clamp_i32(width - system_ui_clamp_i32(short_side / 8, 28, 64), 176, 380);
    int32_t clock_center_y = system_ui_clamp_i32(height * SYSTEM_UI_HOME_CLOCK_CENTER_PCT / 100, clock_h / 2 + 64, height - 48);
    int32_t date_y = system_ui_clamp_i32(height * SYSTEM_UI_HOME_DATE_Y_PCT / 100, clock_center_y + clock_h / 2 + 4, height - 42);

    return (system_ui_home_layout_t) {
        .pad = system_ui_clamp_i32(short_side / 16, 14, 30),
        .header_y = header_y,
        .status_h = status_h,
        .clock_y = clock_center_y - clock_h / 2,
        .clock_w = clock_w,
        .clock_h = clock_h,
        .date_y = date_y,
    };
}

static void system_ui_home_update_clock_locked(void)
{
    time_t now = time(NULL);
    struct tm tm_now = {0};
    char time_text[16];
    char date_text[32];

    if (now > 0 && localtime_r(&now, &tm_now)) {
        strftime(time_text, sizeof(time_text), "%H:%M", &tm_now);
        if (system_ui_use_chinese()) {
            static const char *const weekdays[] = {"日", "一", "二", "三", "四", "五", "六"};
            snprintf(date_text, sizeof(date_text), "%d月%d日 周%s", tm_now.tm_mon + 1, tm_now.tm_mday, weekdays[tm_now.tm_wday]);
        } else {
            strftime(date_text, sizeof(date_text), "%a, %d %b", &tm_now);
        }
    } else {
        snprintf(time_text, sizeof(time_text), "--:--");
        snprintf(date_text, sizeof(date_text), "---  --.--");
    }

    if (s_ui.time_label && strcmp(lv_label_get_text(s_ui.time_label), time_text)) {
        lv_label_set_text(s_ui.time_label, time_text);
    }
    if (s_ui.date_label && strcmp(lv_label_get_text(s_ui.date_label), date_text)) {
        lv_label_set_text(s_ui.date_label, date_text);
    }
}

static void system_ui_home_clock_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    system_ui_home_update_clock_locked();
}

void system_ui_home_update_locked(void)
{
    char status[96];
    bool narrow = s_ui.voice.open && s_ui.width < SYSTEM_UI_HOME_VOICE_NARROW_WIDTH;
    if (s_ui.network.ap_ssid[0]) {
        const char *wifi = s_ui.network.sta_connected ? system_ui_caption("已连接", "WIFI ON") : system_ui_caption("未连接", "WIFI OFF");
        snprintf(status, sizeof(status), "%s  |  %s %s", wifi, system_ui_caption("热点", "AP"), s_ui.network.ap_ssid);
    } else if (s_ui.network.sta_connected) {
        snprintf(status, sizeof(status), "%s", system_ui_caption("已连接", narrow ? "WiFi" : "WIFI ON"));
    } else {
        snprintf(status, sizeof(status), "%s", system_ui_caption("未连接", narrow ? "OFF" : "WIFI OFF"));
    }

    if (s_ui.status_label) {
        lv_label_set_text(s_ui.status_label, status);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
        if (system_ui_christmas_full() && s_ui.home_lobster) {
            lv_obj_invalidate(lv_obj_get_parent(s_ui.status_label));
        }
#endif
    }
    system_ui_home_update_clock_locked();
}

esp_err_t system_ui_set_language(system_ui_language_t language)
{
    if ((unsigned)language > SYSTEM_UI_LANGUAGE_EN) {
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(system_ui_lock(), SYSTEM_UI_TAG, "lock failed");
    if (!s_ui.started) {
        system_ui_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_ui.language != language) {
        s_ui.language = language;
        system_ui_home_update_locked();
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
        system_ui_home_lobster_language_locked();
#endif
        system_ui_voice_language_locked();
    }
    system_ui_unlock();
    return ESP_OK;
}

static esp_err_t system_ui_home_create_status_bar_locked(const system_ui_home_layout_t *layout, int32_t reserved_width)
{
    int32_t left = layout->pad;
    if (s_ui.voice.open) {
        int32_t shortcut_w = s_ui.width >= SYSTEM_UI_HOME_VOICE_WIDE_WIDTH ? 84 : 44;
        int32_t inset = shortcut_w + 6;
        ESP_RETURN_ON_ERROR(system_ui_voice_shortcut_locked(left, layout->header_y - 2, shortcut_w, layout->status_h),
                            SYSTEM_UI_TAG, "create voice shortcut failed");
        left += inset;
        if (!reserved_width && s_ui.width >= SYSTEM_UI_HOME_VOICE_WIDE_WIDTH) {
            reserved_width = inset;
        }
    }
    int32_t status_w = (int32_t)s_ui.width - left - layout->pad - reserved_width;
    lv_obj_t *bar = lv_obj_create(s_ui.home_tile);
    ESP_RETURN_ON_FALSE(bar != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create status bar failed");
    lv_obj_set_size(bar, status_w, layout->status_h);
    lv_obj_align(bar, LV_ALIGN_TOP_LEFT, left, layout->header_y - 2);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    /* Keep network state centered at the top as one compact status group. */
    s_ui.status_label = lv_label_create(bar);
    ESP_RETURN_ON_FALSE(s_ui.status_label != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create status failed");
    lv_obj_set_size(s_ui.status_label, status_w, layout->status_h);
    lv_label_set_long_mode(s_ui.status_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(s_ui.status_label, system_ui_color(SYSTEM_UI_COLOR_MUTED), 0);
    lv_obj_set_style_text_align(s_ui.status_label, LV_TEXT_ALIGN_CENTER, 0);
    system_ui_apply_font(s_ui.status_label);

    return ESP_OK;
}

static esp_err_t start_home_clock(void)
{
    s_ui.home_clock_timer = lv_timer_create(system_ui_home_clock_timer_cb, 1000, NULL);
    ESP_RETURN_ON_FALSE(s_ui.home_clock_timer, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create home clock timer failed");
    system_ui_home_update_locked();
    return ESP_OK;
}

static esp_err_t system_ui_create_home_tile_locked(void)
{
    system_ui_home_layout_t layout = system_ui_home_layout();
    lv_dir_t dir = s_ui.launcher_app_count > 0 ? LV_DIR_RIGHT : LV_DIR_NONE;

    /* The home page is the first tile; launcher pages, when present, sit to the right. */
    s_ui.home_tile = lv_tileview_add_tile(s_ui.tileview, 0, 0, dir);
    ESP_RETURN_ON_FALSE(s_ui.home_tile != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create home tile failed");
    lv_obj_set_style_bg_color(s_ui.home_tile, system_ui_color(SYSTEM_UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_ui.home_tile, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.home_tile, 0, 0);
    lv_obj_set_style_pad_all(s_ui.home_tile, 0, 0);
    lv_obj_clear_flag(s_ui.home_tile, LV_OBJ_FLAG_SCROLLABLE);
    system_ui_apply_font(s_ui.home_tile);

    bool compact_clock = false;
    const lv_font_t *font = s_ui.font ? s_ui.font : lv_font_get_default();
    int32_t line_height = lv_font_get_line_height(font);
    if (s_ui.voice.open) {
        layout.status_h = system_ui_max_i32(layout.status_h, system_ui_max_i32(line_height + 4, 34));
    }
    int32_t content_w = (int32_t)s_ui.width - layout.pad * 2;
    int32_t compact_time_w = system_ui_min_i32(content_w, SYSTEM_UI_HOME_COMPACT_TIME_WIDTH);
    int32_t compact_clock_h = system_ui_max_i32(SYSTEM_UI_HOME_COMPACT_CLOCK_HEIGHT, line_height);
    bool inline_time = s_ui.width >= SYSTEM_UI_HOME_INLINE_TIME_MIN_WIDTH &&
                       s_ui.height < SYSTEM_UI_HOME_INLINE_TIME_MAX_HEIGHT;
    int32_t compact_status_h = system_ui_max_i32(layout.status_h, line_height);
    int32_t compact_clock_y = layout.header_y - 2 + (inline_time ? 0 : compact_status_h);
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
    int32_t header_bottom = compact_clock_y + (inline_time ? compact_status_h : compact_clock_h);
    esp_err_t lobster = system_ui_home_lobster_create_locked(header_bottom + layout.pad / 3, layout.pad);
    compact_clock = lobster == ESP_OK;
    if (lobster != ESP_OK && lobster != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(SYSTEM_UI_TAG, "Home lobster unavailable: %s", esp_err_to_name(lobster));
    }
#endif
    if (compact_clock) {
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
        if (system_ui_christmas_full()) {
            ESP_RETURN_ON_ERROR(system_ui_christmas_header_locked(), SYSTEM_UI_TAG, "create wish header failed");
            return start_home_clock();
        }
#endif
        layout.status_h = compact_status_h;
    }
    inline_time = inline_time && compact_clock;
    bool show_date = !compact_clock || (!inline_time &&
                                        content_w >= SYSTEM_UI_HOME_COMPACT_TIME_WIDTH + SYSTEM_UI_HOME_COMPACT_DATE_WIDTH);
    ESP_RETURN_ON_ERROR(system_ui_home_create_status_bar_locked(&layout, inline_time ? compact_time_w : 0),
                        SYSTEM_UI_TAG, "create status bar failed");

    s_ui.time_label = lv_label_create(s_ui.home_tile);
    ESP_RETURN_ON_FALSE(s_ui.time_label != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create time failed");
    lv_obj_set_size(s_ui.time_label, compact_clock ? compact_time_w : layout.clock_w,
                    compact_clock ? compact_clock_h : layout.clock_h);
    lv_label_set_long_mode(s_ui.time_label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_ui.time_label, system_ui_color(SYSTEM_UI_COLOR_TEXT), 0);
    lv_obj_set_style_text_align(s_ui.time_label, LV_TEXT_ALIGN_CENTER, 0);
    if (compact_clock) {
        system_ui_apply_font(s_ui.time_label);
        if (inline_time) {
            lv_obj_set_height(s_ui.time_label, layout.status_h);
            lv_obj_align(s_ui.time_label, LV_ALIGN_TOP_RIGHT, -layout.pad, compact_clock_y);
        } else {
            lv_obj_align(s_ui.time_label, LV_ALIGN_TOP_MID, show_date ? SYSTEM_UI_HOME_COMPACT_TIME_X : 0,
                         compact_clock_y);
        }
    } else {
        system_ui_apply_clock_font(s_ui.time_label);
        lv_obj_align(s_ui.time_label, LV_ALIGN_TOP_MID, 0, layout.clock_y);
    }

    if (show_date) {
        s_ui.date_label = lv_label_create(s_ui.home_tile);
        ESP_RETURN_ON_FALSE(s_ui.date_label != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create date failed");
        lv_obj_set_width(s_ui.date_label, compact_clock ? SYSTEM_UI_HOME_COMPACT_DATE_WIDTH : layout.clock_w);
        lv_obj_set_style_text_color(s_ui.date_label, system_ui_color(SYSTEM_UI_COLOR_MUTED), 0);
        lv_obj_set_style_text_align(s_ui.date_label, LV_TEXT_ALIGN_CENTER, 0);
        system_ui_apply_font(s_ui.date_label);
        lv_obj_align(s_ui.date_label, LV_ALIGN_TOP_MID, compact_clock ? SYSTEM_UI_HOME_COMPACT_DATE_X : 0,
                     compact_clock ? compact_clock_y : layout.date_y);
    }

    return start_home_clock();
}

esp_err_t system_ui_create_home_locked(void)
{
    ESP_RETURN_ON_ERROR(system_ui_launcher_load_locked(), SYSTEM_UI_TAG, "load launcher failed");

    s_ui.home_screen = lv_obj_create(NULL);
    ESP_RETURN_ON_FALSE(s_ui.home_screen != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create home failed");
    lv_obj_set_style_bg_color(s_ui.home_screen, system_ui_color(SYSTEM_UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_ui.home_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.home_screen, 0, 0);
    lv_obj_set_style_pad_all(s_ui.home_screen, 0, 0);
    lv_obj_clear_flag(s_ui.home_screen, LV_OBJ_FLAG_SCROLLABLE);

    s_ui.tileview = lv_tileview_create(s_ui.home_screen);
    ESP_RETURN_ON_FALSE(s_ui.tileview != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create tileview failed");
    lv_obj_set_size(s_ui.tileview, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_ui.tileview, system_ui_color(SYSTEM_UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_ui.tileview, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.tileview, 0, 0);
    lv_obj_set_style_pad_all(s_ui.tileview, 0, 0);
    lv_obj_set_scrollbar_mode(s_ui.tileview, LV_SCROLLBAR_MODE_OFF);

    ESP_RETURN_ON_ERROR(system_ui_create_home_tile_locked(), SYSTEM_UI_TAG, "create home tile failed");
    ESP_RETURN_ON_ERROR(system_ui_launcher_create_pages_locked(), SYSTEM_UI_TAG, "create launcher pages failed");
    lv_tileview_set_tile(s_ui.tileview, s_ui.home_tile, LV_ANIM_OFF);
    system_ui_load_screen_locked(s_ui.home_screen);
    return ESP_OK;
}

esp_err_t system_ui_show_home(void)
{
    ESP_RETURN_ON_FALSE(s_ui.started && s_ui.home_screen, ESP_ERR_INVALID_STATE,
                        SYSTEM_UI_TAG, "runtime not started");
    ESP_RETURN_ON_FALSE(!display_service_has_exclusive_session(), ESP_ERR_INVALID_STATE,
                        SYSTEM_UI_TAG, "exclusive display session active");
    ESP_RETURN_ON_ERROR(system_ui_lock(), SYSTEM_UI_TAG, "lock failed");
    if (s_ui.tileview && s_ui.home_tile) {
        lv_tileview_set_tile(s_ui.tileview, s_ui.home_tile, LV_ANIM_OFF);
    }
    system_ui_load_screen_locked(s_ui.home_screen);
    system_ui_unlock();
    return ESP_OK;
}

esp_err_t system_ui_reload_home(void)
{
    ESP_RETURN_ON_FALSE(s_ui.started, ESP_ERR_INVALID_STATE,
                        SYSTEM_UI_TAG, "runtime not started");
    ESP_RETURN_ON_ERROR(system_ui_lock(), SYSTEM_UI_TAG, "lock failed");
    if (!s_ui.started) {
        system_ui_unlock();
        ESP_LOGE(SYSTEM_UI_TAG, "runtime stopped before home reload");
        return ESP_ERR_INVALID_STATE;
    }
    if (display_service_has_exclusive_session()) {
        /* Keep the current default screen valid until the exclusive owner releases it. */
        s_ui.home_reload_pending = true;
        system_ui_unlock();
        ESP_LOGI(SYSTEM_UI_TAG, "home reload deferred until exclusive display exits");
        return ESP_OK;
    }
    s_ui.home_reload_pending = false;
    system_ui_delete_home_locked();
    esp_err_t err = system_ui_create_home_locked();
    if (err == ESP_OK) {
        display_service_set_default_screen_locked(s_ui.home_screen);
    } else {
        system_ui_delete_home_locked();
        display_service_set_default_screen_locked(NULL);
    }
    system_ui_unlock();
    return err;
}

void system_ui_delete_home_locked(void)
{
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
    system_ui_home_lobster_delete_locked();
#endif
    if (s_ui.home_clock_timer) {
        lv_timer_delete(s_ui.home_clock_timer);
        s_ui.home_clock_timer = NULL;
    }
    if (s_ui.home_screen) {
        display_service_set_default_screen_locked(NULL);
        lv_obj_delete(s_ui.home_screen);
    }
    system_ui_launcher_delete_locked();
    s_ui.home_screen = NULL;
    s_ui.home_tile = NULL;
    s_ui.tileview = NULL;
    s_ui.launcher_first_tile = NULL;
    s_ui.status_label = NULL;
    s_ui.time_label = NULL;
    s_ui.date_label = NULL;
    s_ui.voice_shortcut_label = NULL;
}
