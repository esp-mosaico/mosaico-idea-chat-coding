/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "system_ui_private.h"

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
#include <stdlib.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "src/draw/lv_draw_triangle.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#define STATUS_WIDTH 156
#define WIFI_ICON_WIDTH 32
#define CLOCK_ROW_GAP 20
#define GARLAND_RIGHT_INSET 90
#define GARLAND_LINE_WIDTH 2
#define GARLAND_HEIGHT 32
#define GARLAND_BULB_OFFSET 3
#define GARLAND_BULB_RADIUS 5
#define TREE_GREEN 0x10543f
#define TREE_SHADE 0x0d493b
#define CABIN_WALL 0x844224
#define SNOW_SHADOW 0x115c55

// The wallpaper stays in screen coordinates. The launcher header moves with its tile.
typedef struct {
    lv_layer_t *layer;
    lv_area_t bounds;
} painting_t;

static painting_t painting(lv_event_t *event)
{
    painting_t p = {.layer = lv_event_get_layer(event)};
    lv_obj_get_coords(lv_event_get_target(event), &p.bounds);
    return p;
}

static bool visible(const painting_t *p, int left, int top, int right, int bottom)
{
    const lv_area_t *clip = &p->layer->phy_clip_area;
    return p->bounds.x1 + left <= clip->x2 && p->bounds.x1 + right >= clip->x1 &&
           p->bounds.y1 + top <= clip->y2 && p->bounds.y1 + bottom >= clip->y1;
}

static void patch(const painting_t *p, int x, int y, int w, int h, int radius, uint32_t color)
{
    if (!visible(p, x, y, x + w - 1, y + h - 1)) {
        return;
    }
    x += p->bounds.x1;
    y += p->bounds.y1;
    lv_area_t area = {x, y, x + w - 1, y + h - 1};
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = system_ui_color(color);
    dsc.radius = radius;
    lv_draw_rect(p->layer, &dsc, &area);
}

static void dot(const painting_t *p, int x, int y, int r, uint32_t color)
{
    patch(p, x - r, y - r, 2 * r, 2 * r, r, color);
}

static void line(const painting_t *p, int x, int y, int end_x, int end_y, int width, uint32_t color)
{
    if (!visible(p, LV_MIN(x, end_x) - width, LV_MIN(y, end_y) - width,
                 LV_MAX(x, end_x) + width, LV_MAX(y, end_y) + width)) {
        return;
    }
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.p1 = (lv_point_precise_t) {
        p->bounds.x1 + x, p->bounds.y1 + y
    };
    dsc.p2 = (lv_point_precise_t) {
        p->bounds.x1 + end_x, p->bounds.y1 + end_y
    };
    dsc.width = width;
    dsc.round_start = true;
    dsc.round_end = true;
    dsc.color = system_ui_color(color);
    lv_draw_line(p->layer, &dsc);
}

static void triangle(const painting_t *p, int x, int y, int left, int right, int bottom, uint32_t color)
{
    if (!visible(p, left, LV_MIN(y, bottom), right, LV_MAX(y, bottom))) {
        return;
    }
    lv_draw_triangle_dsc_t dsc;
    lv_draw_triangle_dsc_init(&dsc);
    dsc.p[0] = (lv_point_precise_t) {
        p->bounds.x1 + x, p->bounds.y1 + y
    };
    dsc.p[1] = (lv_point_precise_t) {
        p->bounds.x1 + left, p->bounds.y1 + bottom
    };
    dsc.p[2] = (lv_point_precise_t) {
        p->bounds.x1 + right, p->bounds.y1 + bottom
    };
    dsc.color = system_ui_color(color);
    lv_draw_triangle(p->layer, &dsc);
}

static void tree(const painting_t *p, int x, int y, int unit)
{
    patch(p, x - unit / 2, y - 2 * unit, unit, 2 * unit, 0, CABIN_WALL);
    for (int tier = 0; tier < 3; ++tier) {
        int width = (8 - tier) * unit / 2;
        int base = y - (3 + 5 * tier) * unit / 2;
        triangle(p, x, base - 5 * unit, x - width, x + width, base, tier == 1 ? TREE_SHADE : TREE_GREEN);
        for (int bulb = -1; bulb <= 1; ++bulb) {
            dot(p, x + bulb * width / 2, base - unit * (6 + bulb) / 4, unit / 3, CHRISTMAS_GOLD);
        }
        if (tier == 2) {
            triangle(p, x, base - 5 * unit, x - unit * 3 / 2, x + unit * 3 / 2, base - 5 * unit / 2, CHRISTMAS_CREAM);
            dot(p, x - unit, base - 5 * unit / 2, unit / 2, CHRISTMAS_CREAM);
            dot(p, x + unit, base - 5 * unit / 2, unit / 2, CHRISTMAS_CREAM);
        } else {
            int side = tier ? -1 : 1;
            line(p, x + side * (width - unit), base - unit / 2, x + side * width / 2,
                 base - unit, unit, CHRISTMAS_CREAM);
        }
    }
}

static void village(const painting_t *p, int w, int h)
{
    int ground = h - 76;
    tree(p, 89, ground + 7, 6);
    tree(p, 44, ground + 10, 10);
    tree(p, w - 37, ground + 10, 9);
    int x = w - 91;
    patch(p, x - 24, ground - 28, 59, 38, 0, CABIN_WALL);
    triangle(p, x, ground - 46, x - 24, x + 35, ground - 25, CABIN_WALL);
    patch(p, x + 17, ground - 54, 11, 28, 0, CABIN_WALL);
    patch(p, x + 14, ground - 58, 17, 7, 3, CHRISTMAS_CREAM);
    line(p, x - 28, ground - 24, x, ground - 51, 12, CHRISTMAS_CREAM);
    line(p, x, ground - 51, x + 39, ground - 24, 12, CHRISTMAS_CREAM);
    for (int i = 0; i < 4; ++i) {
        patch(p, x - 11 + i % 2 * 11, ground - 23 + i / 2 * 11, 9, 9, 2, CHRISTMAS_GOLD);
    }
    patch(p, 0, ground + 9, w, h - ground, 0, SYSTEM_UI_COLOR_LINE);
    triangle(p, w / 3, ground - 4, -w / 4, 2 * w / 3, ground + 10, SYSTEM_UI_COLOR_LINE);
    triangle(p, w - 64, ground - 7, w / 3, w + 36, ground + 10, SYSTEM_UI_COLOR_LINE);
    triangle(p, w / 2, ground + 8, 0, w + w / 2, ground + 30, SNOW_SHADOW);
    patch(p, 0, ground + 31, w, h - ground, 0, SYSTEM_UI_COLOR_SURFACE);
    triangle(p, w / 4, ground + 7, -w / 2, w, ground + 32, SYSTEM_UI_COLOR_SURFACE);
    triangle(p, w, ground + 20, w / 2, w + 1, ground + 32, SYSTEM_UI_COLOR_SURFACE);
}

static void snow(lv_event_t *event)
{
    painting_t p = painting(event);
    int w = lv_area_get_width(&p.bounds);
    int h = lv_area_get_height(&p.bounds);
    static const int16_t flakes[][2] = {
        {103, 173}, {66, 230}, {26, 192}, {-43, 121}, {-32, 242}, {-88, 223},
        {-73, 301}, {-154, 366}, {119, 332}, {38, 279}, {-168, 142}
    };
    static const int16_t stars[][3] = {{53, 148, 14}, {76, 271, 8}, {-58, 174, 11}, {-104, 276, 10}};
    for (size_t i = 0; i < sizeof(flakes) / sizeof(flakes[0]); ++i) {
        int x = flakes[i][0];
        dot(&p, x < 0 ? w + x : x, flakes[i][1], 2, CHRISTMAS_CREAM);
    }
    for (size_t i = 0; i < sizeof(stars) / sizeof(stars[0]); ++i) {
        int x = stars[i][0] < 0 ? w + stars[i][0] : stars[i][0];
        int y = stars[i][1], r = stars[i][2];
        triangle(&p, x, y - r, x - r / 3, x + r / 3, y + 1, CHRISTMAS_GOLD);
        triangle(&p, x, y + r, x - r / 3, x + r / 3, y - 1, CHRISTMAS_GOLD);
        triangle(&p, x, y - r / 3, x - r, x + r, y, CHRISTMAS_GOLD);
        triangle(&p, x, y + r / 3, x - r, x + r, y, CHRISTMAS_GOLD);
    }
    if (p.layer->phy_clip_area.y2 >= p.bounds.y2 - 200) {
        village(&p, w, h);
    }
}

static void garland(lv_event_t *event)
{
    painting_t p = painting(event);
    int width = lv_area_get_width(&p.bounds) - GARLAND_LINE_WIDTH;
    int last_x = 0, last_y = 0;
    for (int i = 1; i <= 10; ++i) {
        int u = i % 5;
        int x = width * i / 10;
        int y = GARLAND_HEIGHT * u * (5 - u) / 7;
        line(&p, last_x, last_y, x, y, GARLAND_LINE_WIDTH, SYSTEM_UI_COLOR_LINE);
        if ((i - 1) % 5) {
            dot(&p, last_x, last_y + GARLAND_BULB_OFFSET, GARLAND_BULB_RADIUS, i % 2 ? CHRISTMAS_RED : CHRISTMAS_GOLD);
        }
        last_x = x;
        last_y = y;
    }
}

static lv_obj_t *group(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    if (obj) {
        lv_obj_remove_style_all(obj);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
    return obj;
}

void system_ui_christmas_wallpaper_locked(void)
{
    if (!lv_obj_add_event_cb(s_ui.home_screen, snow, LV_EVENT_DRAW_MAIN, NULL)) {
        return;
    }
#if LV_USE_SNAPSHOT
    // Cache one opaque background before the tileview is added. Keep the
    // vector drawing callback on larger panels or when PSRAM is scarce.
    if (s_ui.width != CHRISTMAS_MIN_SIDE || s_ui.height != CHRISTMAS_MIN_SIDE) {
        return;
    }
    const lv_color_format_t format = LV_COLOR_FORMAT_RGB565;
    uint32_t stride = lv_draw_buf_width_to_stride(s_ui.width, format);
    size_t bytes = stride * s_ui.height;
    void *pixels = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pixels) {
        return;
    }
    if (lv_draw_buf_init(&s_ui.wallpaper, s_ui.width, s_ui.height, format, stride, pixels, bytes) != LV_RESULT_OK ||
            lv_snapshot_take_to_draw_buf(s_ui.home_screen, format, &s_ui.wallpaper) != LV_RESULT_OK) {
        free(pixels);
        s_ui.wallpaper = (lv_draw_buf_t) {
            0
        };
        return;
    }
    lv_obj_remove_event_cb(s_ui.home_screen, snow);
    lv_obj_set_style_bg_image_src(s_ui.home_screen, &s_ui.wallpaper, 0);
#endif
}

void system_ui_christmas_release_wallpaper_locked(void)
{
    if (s_ui.wallpaper.data) {
        lv_image_cache_drop(&s_ui.wallpaper);
        free(s_ui.wallpaper.data);
        s_ui.wallpaper = (lv_draw_buf_t) {
            0
        };
    }
}

void system_ui_christmas_garland(lv_obj_t *tile)
{
    lv_obj_t *decor = group(tile);
    if (decor) {
        lv_obj_set_size(decor, s_ui.width - GARLAND_RIGHT_INSET + GARLAND_LINE_WIDTH,
                        GARLAND_HEIGHT + GARLAND_BULB_OFFSET + GARLAND_BULB_RADIUS);
        if (!lv_obj_add_event_cb(decor, garland, LV_EVENT_DRAW_MAIN, NULL)) {
            lv_obj_delete(decor);
        }
    }
}

void system_ui_christmas_voice_icon(lv_event_t *event)
{
    painting_t p = painting(event);
    lv_obj_t *label = lv_event_get_user_data(event);
    int x = lv_obj_get_x(label) + CHRISTMAS_MIC_RADIUS;
    int y = lv_area_get_height(&p.bounds) / 2;
    switch (s_ui.voice_shortcut_phase) {
    case SYSTEM_UI_VOICE_SPEAKING:
        for (int i = -2; i <= 2; ++i) {
            int h = i == 0 ? 10 : (i == -1 || i == 1) ? 6 : 3;
            line(&p, x + i * 4, y - h, x + i * 4, y + h, 2, SYSTEM_UI_COLOR_BUTTON_TEXT);
        }
        return;
    case SYSTEM_UI_VOICE_WAITING:
    case SYSTEM_UI_VOICE_TOOL:
    case SYSTEM_UI_VOICE_CONNECTING:
    case SYSTEM_UI_VOICE_STOPPING:
        for (int i = -1; i <= 1; ++i) {
            dot(&p, x + i * 7, y, 2, SYSTEM_UI_COLOR_BUTTON_TEXT);
        }
        return;
    default:
        break;
    }
    patch(&p, x - 4, y - 11, 8, 14, 4, SYSTEM_UI_COLOR_BUTTON_TEXT);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center = (lv_point_t) {
        p.bounds.x1 + x, p.bounds.y1 + y - 1
    };
    arc.color = system_ui_color(SYSTEM_UI_COLOR_BUTTON_TEXT);
    arc.radius = CHRISTMAS_MIC_RADIUS;
    arc.width = 2;
    arc.end_angle = 180;
    lv_draw_arc(p.layer, &arc);
    patch(&p, x - 1, y + 6, 2, 4, 0, SYSTEM_UI_COLOR_BUTTON_TEXT);
    patch(&p, x - 5, y + 9, 10, 2, 1, SYSTEM_UI_COLOR_BUTTON_TEXT);
}

static void wifi(lv_event_t *event)
{
    painting_t p = painting(event);
    int y = lv_area_get_height(&p.bounds) / 2 + 8;
    uint32_t color = s_ui.network.sta_connected ? CHRISTMAS_MINT : SYSTEM_UI_COLOR_MUTED;
    dot(&p, 12, y, 2, color);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center = (lv_point_t) {
        p.bounds.x1 + 12, p.bounds.y1 + y
    };
    arc.color = system_ui_color(color);
    arc.width = 2;
    arc.start_angle = 226;
    arc.end_angle = 314;
    for (int r = 7; r <= 17; r += 5) {
        arc.radius = r;
        lv_draw_arc(p.layer, &arc);
    }
}

esp_err_t system_ui_christmas_header_locked(void)
{
    const lv_font_t *font = s_ui.font ? s_ui.font : lv_font_get_default();
    int32_t line = lv_font_get_line_height(font);
    lv_obj_t *status = group(s_ui.home_tile);
    lv_obj_t *clock_row = group(s_ui.home_tile);
    ESP_RETURN_ON_FALSE(status && clock_row, ESP_ERR_NO_MEM, SYSTEM_UI_TAG, "create header groups failed");
    lv_obj_set_size(status, LV_SIZE_CONTENT, line);
    lv_obj_set_style_pad_left(status, WIFI_ICON_WIDTH, 0);
    lv_obj_align(status, LV_ALIGN_TOP_RIGHT, -CHRISTMAS_MARGIN, CHRISTMAS_STATUS_Y - line / 2);
    s_ui.status_label = lv_label_create(status);
    s_ui.time_label = lv_label_create(clock_row);
    s_ui.date_label = lv_label_create(clock_row);
    ESP_RETURN_ON_FALSE(s_ui.status_label && s_ui.time_label && s_ui.date_label, ESP_ERR_NO_MEM,
                        SYSTEM_UI_TAG, "create header labels failed");
    lv_obj_set_style_max_width(s_ui.status_label, STATUS_WIDTH - WIFI_ICON_WIDTH, 0);
    lv_label_set_long_mode(s_ui.status_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(s_ui.status_label, system_ui_color(SYSTEM_UI_COLOR_MUTED), 0);
    lv_obj_align(s_ui.status_label, LV_ALIGN_LEFT_MID, 0, 0);
    if (!lv_obj_add_event_cb(status, wifi, LV_EVENT_DRAW_MAIN, NULL)) {
        lv_obj_set_style_pad_left(status, 0, 0);
    }

    lv_obj_set_size(clock_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(clock_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(clock_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(clock_row, CLOCK_ROW_GAP, 0);
    lv_obj_align(clock_row, LV_ALIGN_CENTER, 0, CHRISTMAS_CLOCK_Y - (int32_t)s_ui.height / 2);
    lv_obj_set_style_text_color(clock_row, system_ui_color(SYSTEM_UI_COLOR_TEXT), 0);
    system_ui_apply_clock_font(s_ui.time_label);
    if (s_ui.date_font) {
        lv_obj_set_style_text_font(s_ui.date_label, s_ui.date_font, 0);
    }
    if (s_ui.voice.open) {
        return system_ui_voice_shortcut_locked(((int32_t)s_ui.width - CHRISTMAS_VOICE_WIDTH) / 2,
                                               (int32_t)s_ui.height - CHRISTMAS_FOOTER,
                                               CHRISTMAS_VOICE_WIDTH, CHRISTMAS_VOICE_HEIGHT);
    }
    return ESP_OK;
}
#endif
