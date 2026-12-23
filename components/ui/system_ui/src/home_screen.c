/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "system_ui_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "display_service.h"
#include "esp_check.h"
#include "esp_log.h"

#include "src/core/lv_obj_draw_private.h"
#include "src/misc/lv_area_private.h"
#include "src/misc/lv_timer_private.h"

#define SYSTEM_UI_SWIPE_FRAME_MS 20
#define SYSTEM_UI_SWIPE_TOUCH_MS 10
#define SYSTEM_UI_SWIPE_JOIN_GAP 20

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
    bool show_hotspot = s_ui.network.ap_ssid[0] != '\0';
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
    // The QR page already shows the network name below the code.
    show_hotspot = show_hotspot && !system_ui_home_lobster_network_visible_locked();
    system_ui_home_lobster_refresh_locked();
#endif
    if (show_hotspot) {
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

lv_obj_t *system_ui_add_tile_locked(uint8_t column, lv_dir_t dir)
{
    lv_obj_t *tile = lv_tileview_add_tile(s_ui.tileview, column, 0, dir);
    if (!tile) {
        return NULL;
    }
    // Only the children paint pixels. Scroll damage relies on every tile
    // sharing this transparent, borderless surface.
    lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 0, 0);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    system_ui_apply_font(tile);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (column && system_ui_christmas_full()) {
        system_ui_christmas_garland(tile);
    }
#endif
    return tile;
}

static esp_err_t system_ui_create_home_tile_locked(void)
{
    system_ui_home_layout_t layout = system_ui_home_layout();
    lv_dir_t dir = s_ui.launcher_app_count > 0 ? LV_DIR_RIGHT : LV_DIR_NONE;

    /* The home page is the first tile; launcher pages, when present, sit to the right. */
    s_ui.home_tile = system_ui_add_tile_locked(0, dir);
    ESP_RETURN_ON_FALSE(s_ui.home_tile != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create home tile failed");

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

// LVGL 9.5 only exposes a period setter. Save each existing timer's
// period under the display lock, preserving faster board-specific settings.
static void speed_up_timer(system_ui_timer_period_t *saved, lv_timer_t *timer, uint32_t period)
{
    if (timer && !saved->timer && timer->period > period) {
        saved->timer = timer;
        saved->period = timer->period;
        lv_timer_set_period(timer, period);
    }
}

static void restore_timer(system_ui_timer_period_t *saved)
{
    if (!saved->timer) {
        return;
    }
    // A pointer can be unregistered or animation timing switched to vsync.
    for (lv_timer_t *t = lv_timer_get_next(NULL); t; t = lv_timer_get_next(t)) {
        if (t == saved->timer) {
            lv_timer_set_period(t, saved->period);
            break;
        }
    }
    saved->timer = NULL;
}

static void stop_swipe(void)
{
    restore_timer(&s_ui.swipe_touch);
    restore_timer(&s_ui.swipe_refresh);
    restore_timer(&s_ui.swipe_anim);
}

static void swipe_timing(lv_event_t *event)
{
    if (lv_event_get_target(event) != lv_event_get_current_target(event)) {
        return;
    }
    switch (lv_event_get_code(event)) {
    case LV_EVENT_SCROLL_BEGIN: {
        lv_display_t *display = lv_obj_get_display(s_ui.tileview);
        if (lv_display_get_screen_active(display) != s_ui.home_screen) {
            return;
        }
        lv_indev_t *input = lv_indev_active();
        if (input && lv_indev_get_type(input) == LV_INDEV_TYPE_POINTER && lv_indev_get_state(input) == LV_INDEV_STATE_PRESSED) {
            speed_up_timer(&s_ui.swipe_touch, lv_indev_get_read_timer(input), SYSTEM_UI_SWIPE_TOUCH_MS);
        }
        speed_up_timer(&s_ui.swipe_refresh, lv_display_get_refr_timer(display), SYSTEM_UI_SWIPE_FRAME_MS);
        speed_up_timer(&s_ui.swipe_anim, lv_anim_get_timer(), SYSTEM_UI_SWIPE_FRAME_MS);
        break;
    }
    case LV_EVENT_SCROLL_THROW_BEGIN:
        restore_timer(&s_ui.swipe_touch);
        break;
    case LV_EVENT_SCROLL_END: {
        // The input device can report END while its snap animation is still running.
        lv_point_t target;
        lv_obj_get_scroll_end(s_ui.tileview, &target);
        if (target.x == lv_obj_get_scroll_x(s_ui.tileview)) {
            stop_swipe();
        }
        break;
    }
    case LV_EVENT_REFR_START:
        // A cancelled pointer or an animation deleted before its first
        // tick can disappear without a matching SCROLL_END.
        if ((s_ui.swipe_touch.timer || s_ui.swipe_refresh.timer || s_ui.swipe_anim.timer) &&
                !lv_obj_is_scrolling(s_ui.tileview)) {
            stop_swipe();
        }
        break;
    case LV_EVENT_SCREEN_UNLOAD_START:
        stop_swipe();
        break;
    default:
        break;
    }
}

static void track_tile_scroll(lv_event_t *event)
{
    if (lv_event_get_target(event) != s_ui.tileview) {
        return;
    }
    int32_t x = lv_obj_get_scroll_x(s_ui.tileview);
    int32_t dx = x - s_ui.scroll_x;
    s_ui.scroll_x = x;
    s_ui.scroll_delta = 0;
    lv_display_t *display = lv_obj_get_display(s_ui.tileview);
    if (lv_display_is_invalidation_enabled(display) && lv_display_get_screen_active(display) == s_ui.home_screen &&
            lv_obj_get_scroll_y(s_ui.tileview) == 0 && lv_obj_is_visible(s_ui.tileview) && abs(dx) < (int32_t)s_ui.width) {
        s_ui.scroll_delta = dx;
    }
}

// Keep adjacent title strips together. The gap costs less than another
// object-tree traversal and SPI window, but leave the wider icon gaps alone.
static void scroll_widget(lv_obj_t *child, int32_t dx, lv_area_t *pending)
{
    if (lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    lv_area_t sweep;
    lv_obj_get_coords(child, &sweep);
    int32_t extra = lv_obj_get_ext_draw_size(child);
    lv_area_increase(&sweep, extra, extra);
    // Clip before adding the previous position. Clipping to the screen
    // here would miss trailing pixels when a card slides off the edge.
    lv_obj_t *parent = lv_obj_get_parent(child);
    if (!lv_obj_has_flag(parent, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) {
        lv_area_t clip;
        lv_obj_get_coords(parent, &clip);
        if (!lv_area_intersect(&sweep, &sweep, &clip)) {
            return;
        }
    }
    sweep.x1 += LV_MIN(dx, 0);
    sweep.x2 += LV_MAX(dx, 0);
    if (!lv_obj_area_is_visible(s_ui.tileview, &sweep)) {
        return;
    }
    if (pending->x1 <= pending->x2) {
        if (pending->y1 == sweep.y1 && pending->y2 == sweep.y2 &&
                sweep.x1 <= pending->x2 + SYSTEM_UI_SWIPE_JOIN_GAP &&
                pending->x1 <= sweep.x2 + SYSTEM_UI_SWIPE_JOIN_GAP) {
            pending->x1 = LV_MIN(pending->x1, sweep.x1);
            pending->x2 = LV_MAX(pending->x2, sweep.x2);
            return;
        }
        lv_obj_invalidate_area(s_ui.tileview, pending);
    }
    *pending = sweep;
}

// LVGL 9.5 moves the children, emits SCROLL and immediately invalidates the
// tileview. Narrow just that request, before the panel aligns the rectangles.
static void invalidate_tile_scroll(lv_event_t *event)
{
    int32_t dx = s_ui.scroll_delta;
    if (!dx) {
        return;
    }
    s_ui.scroll_delta = 0;
    lv_area_t *area = lv_event_get_invalidated_area(event);
    if (lv_area_get_width(area) != (int32_t)s_ui.width || lv_area_get_height(area) != (int32_t)s_ui.height) {
        return;
    }

    lv_area_t widgets = {.x2 = -1};
    lv_area_t labels = {.x2 = -1};
    for (uint32_t i = 0; i < lv_obj_get_child_count(s_ui.tileview); ++i) {
        lv_obj_t *tile = lv_obj_get_child(s_ui.tileview, i);
        lv_area_t bounds;
        lv_obj_get_coords(tile, &bounds);
        if (bounds.x2 + LV_MAX(dx, 0) < 0 || bounds.x1 + LV_MIN(dx, 0) >= (int32_t)s_ui.width) {
            continue;
        }
        for (uint32_t j = 0; j < lv_obj_get_child_count(tile); ++j) {
            lv_obj_t *child = lv_obj_get_child(tile, j);
            if (lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) {
                continue;
            }
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
            if (system_ui_home_lobster_scroll_locked(child, dx)) {
                continue;
            }
#endif
            // Transparent cards and QR containers paint only their contents.
            // Include the entire surface while the pressed highlight is visible.
            if (lv_obj_has_flag(child, SYSTEM_UI_FLAG_HIT_TARGET) && !lv_obj_get_style_bg_opa(child, 0) &&
                    !lv_obj_get_ext_draw_size(child)) {
                for (uint32_t k = 0; k < lv_obj_get_child_count(child); ++k) {
                    lv_obj_t *item = lv_obj_get_child(child, k);
                    scroll_widget(item, dx, lv_obj_check_type(item, &lv_label_class) ? &labels : &widgets);
                }
            } else {
                scroll_widget(child, dx, &widgets);
            }
        }
    }
    if (widgets.x1 <= widgets.x2) {
        *area = widgets;
        if (labels.x1 <= labels.x2) {
            lv_obj_invalidate_area(s_ui.tileview, &labels);
        }
    } else if (labels.x1 <= labels.x2) {
        *area = labels;
    }
}

esp_err_t system_ui_create_home_locked(bool show_network)
{
    ESP_RETURN_ON_ERROR(system_ui_launcher_load_locked(), SYSTEM_UI_TAG, "load launcher failed");

    s_ui.home_screen = lv_obj_create(NULL);
    ESP_RETURN_ON_FALSE(s_ui.home_screen != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create home failed");
    lv_obj_set_style_bg_color(s_ui.home_screen, system_ui_color(SYSTEM_UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_ui.home_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.home_screen, 0, 0);
    lv_obj_set_style_pad_all(s_ui.home_screen, 0, 0);
    lv_obj_clear_flag(s_ui.home_screen, LV_OBJ_FLAG_SCROLLABLE);

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (system_ui_christmas_full()) {
        system_ui_christmas_wallpaper_locked();
    }
#endif
    s_ui.tileview = lv_tileview_create(s_ui.home_screen);
    ESP_RETURN_ON_FALSE(s_ui.tileview != NULL, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create tileview failed");
    // Keep the wallpaper on the screen. The theme's SCROLLED style would
    // otherwise invalidate the entire tree when the gesture starts or ends.
    lv_obj_remove_style_all(s_ui.tileview);
    lv_obj_set_size(s_ui.tileview, LV_PCT(100), LV_PCT(100));
    lv_obj_set_scrollbar_mode(s_ui.tileview, LV_SCROLLBAR_MODE_OFF);

    ESP_RETURN_ON_ERROR(system_ui_create_home_tile_locked(), SYSTEM_UI_TAG, "create home tile failed");
    ESP_RETURN_ON_ERROR(system_ui_launcher_create_pages_locked(), SYSTEM_UI_TAG, "create launcher pages failed");
    lv_display_t *display = lv_obj_get_display(s_ui.tileview);
    s_ui.scroll_x = lv_obj_get_scroll_x(s_ui.tileview);
    if (s_ui.launcher_first_tile) {
        ESP_RETURN_ON_FALSE(lv_obj_add_event_cb(s_ui.tileview, swipe_timing, LV_EVENT_ALL, NULL) &&
                            lv_obj_add_event_cb(s_ui.home_screen, swipe_timing, LV_EVENT_SCREEN_UNLOAD_START, NULL),
                            ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "register swipe timing failed");
        lv_display_add_event_cb(display, swipe_timing, LV_EVENT_REFR_START, NULL);
        if (lv_display_get_render_mode(display) == LV_DISPLAY_RENDER_MODE_PARTIAL &&
                lv_obj_add_event_cb(s_ui.tileview, track_tile_scroll, LV_EVENT_SCROLL, NULL)) {
            lv_display_add_event_cb(display, invalidate_tile_scroll, LV_EVENT_INVALIDATE_AREA | LV_EVENT_PREPROCESS, NULL);
        }
    }
    lv_tileview_set_tile(s_ui.tileview, s_ui.home_tile, LV_ANIM_OFF);
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
    if (show_network) {
        system_ui_home_lobster_show_network_locked();
    }
#endif
    system_ui_load_screen_locked(s_ui.home_screen);
    return ESP_OK;
}

const char *system_ui_get_language(void)
{
    if (system_ui_lock() != ESP_OK) {
        return NULL;
    }
    const char *language = s_ui.language == SYSTEM_UI_LANGUAGE_EN ? "en" : "zh-CN";
    system_ui_unlock();
    return language;
}

esp_err_t system_ui_prepare_wifi_setup(void)
{
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
    ESP_RETURN_ON_ERROR(system_ui_lock(), SYSTEM_UI_TAG, "lock failed");
    if (s_ui.started && s_ui.home_lobster && s_ui.tileview && s_ui.home_tile) {
        system_ui_home_lobster_show_network_locked();
        if (system_ui_home_lobster_network_visible_locked()) {
            // Leave the exclusive App screen active until the caller releases the display.
            lv_tileview_set_tile(s_ui.tileview, s_ui.home_tile, LV_ANIM_OFF);
            system_ui_home_update_locked();
            err = ESP_OK;
        }
    }
    system_ui_unlock();
#endif
    return err;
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
    // Loading the App registry triggers a reload during boot, after Wi-Fi starts.
    bool show_network = false;
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
    show_network = system_ui_home_lobster_network_visible_locked();
#endif
    system_ui_delete_home_locked();
    esp_err_t err = system_ui_create_home_locked(show_network);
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
    stop_swipe();
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
    system_ui_home_lobster_delete_locked();
#endif
    if (s_ui.home_clock_timer) {
        lv_timer_delete(s_ui.home_clock_timer);
        s_ui.home_clock_timer = NULL;
    }
    if (s_ui.home_screen) {
        s_ui.scroll_delta = 0;
        lv_display_t *display = lv_obj_get_display(s_ui.home_screen);
        lv_display_remove_event_cb_with_user_data(display, swipe_timing, NULL);
        lv_display_remove_event_cb_with_user_data(display, invalidate_tile_scroll, NULL);
        display_service_set_default_screen_locked(NULL);
        lv_obj_delete(s_ui.home_screen);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
        system_ui_christmas_release_wallpaper_locked();
#endif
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
