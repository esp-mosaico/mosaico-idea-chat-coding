/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "voice_panel.h"
#include "vibration_feedback.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#define VOICE_POLL_MS 33
#define VOICE_READ_BURST 4
#define VOICE_CATCH_UP_MS 15
#define VOICE_REVIEW_MS 250
#define VOICE_NOTICE_MS 4500
// ESP-Mosaico web dark theme used for non-scene themes (classic and clock).
typedef struct {
    uint32_t base;
    uint32_t panel;
    uint32_t inset;
    uint32_t ink;
    uint32_t text;
    uint32_t muted;
    uint32_t primary;
    uint32_t accent;
    uint32_t danger;
    uint32_t stop;
} voice_palette_t;

static const voice_palette_t s_voice_dark_palette = {
    .base = 0x000000,
    .panel = SYSTEM_UI_COLOR_PANEL,
    .inset = 0x191919,
    .ink = SYSTEM_UI_COLOR_ACCENT_TEXT,
    .text = 0xffffff,
    .muted = 0x9aa4b2,
    .primary = SYSTEM_UI_COLOR_ACCENT,
    .accent = 0xff6a2b,
    .danger = 0xf0656a,
    .stop = SYSTEM_UI_COLOR_ACCENT,
};

#define VOICE_BASE    (p->palette.base)
#define VOICE_PANEL   (p->palette.panel)
#define VOICE_INSET   (p->palette.inset)
#define VOICE_INK     (p->palette.ink)
#define VOICE_TEXT    (p->palette.text)
#define VOICE_MUTED   (p->palette.muted)
#define VOICE_PRIMARY (p->palette.primary)
#define VOICE_ACCENT  (p->palette.accent)
#define VOICE_DANGER  (p->palette.danger)
#define VOICE_STOP    (p->palette.stop)

static voice_palette_t voice_palette_from_theme(const system_ui_home_theme_t *theme)
{
    if (!system_ui_home_theme_is_scene(theme)) {
        return s_voice_dark_palette;
    }
    const system_ui_palette_t *palette = &theme->palette;
    return (voice_palette_t) {
        .base = palette->backdrop,
        .panel = palette->panel,
        .inset = palette->surface,
        .ink = palette->accent_text,
        .text = palette->text,
        .muted = palette->muted,
        .primary = palette->accent,
        .accent = palette->muted,
        .danger = 0xff7366,
        .stop = 0xf85948,
    };
}
#define VOICE_SWIPE_EDGE_PCT 3
#define VOICE_SWIPE_DISTANCE_PCT 20
#define VOICE_COMPACT_SIDE 320
#define VOICE_SMALL_FONT_SIZE 19
#define VOICE_COMPACT_FONT_SIZE 17
#define VOICE_FONT_CACHE 96
#define VOICE_READING_WIDTH 640
#define VOICE_ACTION_WIDTH 304
#define VOICE_BINDING_COLUMNS_WIDTH 390
#define VOICE_BINDING_QR_SIDE 120
#define VOICE_BINDING_CODE_SIZE 36

typedef struct {
    uint32_t id;
    lv_obj_t *user, *tool, *reply;
    system_ui_voice_work_t tool_phase;
    char *tool_name; // Owned only for turns with a tool, so the label can be translated again.
} voice_row_t;

typedef enum {
    VOICE_REQUEST_NONE,
    VOICE_REQUEST_START,
    VOICE_REQUEST_END,
    VOICE_REQUEST_LATER,
    VOICE_REQUEST_BACK,
} voice_request_t;

// Only the view owns LVGL objects. Neither Lua nor the service lends it pointers.
struct system_ui_voice_panel {
    system_ui_voice_t *owner;
    voice_palette_t palette;
    bool bottom_mode;
    lv_obj_t *page, *title, *status, *dot, *body, *empty, *wave, *prompt, *hint;
    lv_obj_t *nav, *nav_label, *action, *action_label, *stop;
    lv_obj_t *guide, *binding_scroll, *binding_code, *binding_url, *binding_note, *binding_login, *qr;
    lv_obj_t *binding_intro, *binding_enter;
    bool guide_failed, qr_valid, show_qr;
    lv_timer_t *timer;
    lv_font_t *small_font, *code_font;
    const lv_font_t *text_font;
    int32_t gap, margin, usable;
    uint32_t generation, notice_since, latest, task_id;
    system_ui_voice_work_t task_phase;
    voice_request_t request;
    bool owned, notice, restart_failed, narrow, out_of_memory;
    esp_err_t notice_error;
    voice_row_t rows[SYSTEM_UI_VOICE_TURNS];
    voice_row_t task; // Inserted after task.id. Kept separate from spoken responses.
    system_ui_voice_snapshot_t frame;
};

static bool voice_use_zh(const system_ui_voice_t *voice)
{
    return voice && voice->env.language &&
           *voice->env.language == SYSTEM_UI_LANGUAGE_ZH_CN &&
           system_ui_fonts_has_cjk(voice->env.fonts);
}

static const char *caption(const system_ui_voice_t *voice, const char *zh, const char *en)
{
    return voice_use_zh(voice) ? zh : en;
}

static const char *shortcut_caption(const system_ui_voice_t *voice, int32_t width)
{
    if (voice && voice->shortcut_bottom) {
        switch (voice->shortcut_phase) {
        case SYSTEM_UI_VOICE_CONNECTING:
            return caption(voice, "正在连接…", "Connecting…");
        case SYSTEM_UI_VOICE_PAIRING:
            return caption(voice, "绑定小智", "Pair device");
        case SYSTEM_UI_VOICE_LISTENING:
            return caption(voice, "我在听", "Listening");
        case SYSTEM_UI_VOICE_WAITING:
        case SYSTEM_UI_VOICE_TOOL:
            return caption(voice, "想一想…", "Thinking…");
        case SYSTEM_UI_VOICE_SPEAKING:
            return caption(voice, "正在说话", "Speaking");
        case SYSTEM_UI_VOICE_STOPPING:
            return caption(voice, "结束中…", "Ending…");
        case SYSTEM_UI_VOICE_BINDING_FAILED:
        case SYSTEM_UI_VOICE_FAILED:
            return caption(voice, "重新连接", "Reconnect");
        default:
            return caption(voice, "许个愿吧", "Make a wish");
        }
    }
    return width >= 80 ? caption(voice, "小智", "AI") : "AI";
}

static const char *panel_title(const system_ui_voice_panel_handle_t p, int32_t width)
{
    if (p && p->bottom_mode) {
        return caption(p->owner, "许个愿吧", "Make a wish");
    }
    const system_ui_voice_t *voice = p ? p->owner : NULL;
    return width >= 110 ? caption(voice, "小智对话", "Xiaozhi") : caption(voice, "小智", "AI");
}

static const char *end_caption(system_ui_voice_panel_handle_t p)
{
    return caption(p->owner, p->narrow ? "结束" : "结束对话", "End");
}

static lv_obj_t *box(lv_obj_t *parent, int32_t w, int32_t h, uint32_t color, int32_t radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    if (obj) {
        lv_obj_remove_style_all(obj);
        lv_obj_set_size(obj, w, h);
        lv_obj_set_style_radius(obj, radius, 0);
        lv_obj_set_style_bg_color(obj, system_ui_color(color), 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    }
    return obj;
}

static lv_obj_t *label(lv_obj_t *parent, uint32_t color, lv_text_align_t align)
{
    lv_obj_t *obj = lv_label_create(parent);
    if (obj) {
        lv_obj_set_width(obj, LV_PCT(100));
        lv_obj_set_style_text_align(obj, align, 0);
        lv_obj_set_style_text_color(obj, system_ui_color(color), 0);
        lv_label_set_text(obj, "");
    }
    return obj;
}

static bool update_text(lv_obj_t *obj, const char *value)
{
    if (!strcmp(lv_label_get_text(obj), value)) {
        return false;
    }
    if (*value) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(obj, value);
    return true;
}

void system_ui_voice_init(system_ui_voice_t *voice, const system_ui_voice_config_t *ops,
                          const system_ui_voice_env_t *env)
{
    if (!voice) {
        return;
    }
    *voice = (system_ui_voice_t) {
        .ops = ops ? *ops : (system_ui_voice_config_t) {
            0
        },
        .env = env ? *env : (system_ui_voice_env_t) {
            0
        },
    };
}

bool system_ui_voice_is_open(const system_ui_voice_t *voice)
{
    return voice && voice->panel != NULL;
}

static void pressed(lv_event_t *event)
{
    system_ui_voice_t *voice = lv_event_get_user_data(event);
    esp_err_t err = system_ui_voice_show_locked(voice, false);
    if (err != ESP_OK) {
        ESP_LOGW(SYSTEM_UI_TAG, "Voice panel: %s", esp_err_to_name(err));
    }
}

static void draw_shortcut_patch(lv_layer_t *layer, const lv_area_t *bounds,
                                int32_t x, int32_t y, int32_t w, int32_t h, int32_t radius, uint32_t color)
{
    lv_area_t area = {bounds->x1 + x, bounds->y1 + y, bounds->x1 + x + w - 1, bounds->y1 + y + h - 1};
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = system_ui_color(color);
    dsc.radius = radius;
    lv_draw_rect(layer, &dsc, &area);
}

static void draw_shortcut_icon(lv_event_t *event)
{
    system_ui_voice_t *voice = lv_event_get_user_data(event);
    if (!voice || !voice->shortcut_bottom || !voice->shortcut_label) {
        return;
    }
    lv_layer_t *layer = lv_event_get_layer(event);
    lv_area_t bounds;
    lv_obj_get_coords(lv_event_get_target(event), &bounds);
    system_ui_voice_shortcut_metrics_t metrics = system_ui_voice_shortcut_metrics(voice);
    int32_t r = metrics.mic_radius > 0 ? metrics.mic_radius : 8;
    int32_t x = lv_obj_get_x(voice->shortcut_label) + r;
    int32_t y = lv_area_get_height(&bounds) / 2;
    uint32_t ink = voice->shortcut_ink;
    switch (voice->shortcut_phase) {
    case SYSTEM_UI_VOICE_SPEAKING:
        for (int i = -2; i <= 2; ++i) {
            int32_t h = i == 0 ? 10 : (i == -1 || i == 1) ? 6 : 3;
            lv_draw_line_dsc_t line_dsc;
            lv_draw_line_dsc_init(&line_dsc);
            line_dsc.p1 = (lv_point_precise_t) {
                bounds.x1 + x + i * 4, bounds.y1 + y - h
            };
            line_dsc.p2 = (lv_point_precise_t) {
                bounds.x1 + x + i * 4, bounds.y1 + y + h
            };
            line_dsc.width = 2;
            line_dsc.round_start = true;
            line_dsc.round_end = true;
            line_dsc.color = system_ui_color(ink);
            lv_draw_line(layer, &line_dsc);
        }
        return;
    case SYSTEM_UI_VOICE_WAITING:
    case SYSTEM_UI_VOICE_TOOL:
    case SYSTEM_UI_VOICE_CONNECTING:
    case SYSTEM_UI_VOICE_STOPPING:
        for (int i = -1; i <= 1; ++i) {
            draw_shortcut_patch(layer, &bounds, x + i * 7 - 2, y - 2, 4, 4, 2, ink);
        }
        return;
    default:
        break;
    }
    int32_t cap_h = r * 2 - 2;
    draw_shortcut_patch(layer, &bounds, x - r / 2, y - r - 3, r, cap_h, r / 2, ink);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center = (lv_point_t) {
        bounds.x1 + x, bounds.y1 + y - 1
    };
    arc.color = system_ui_color(ink);
    arc.radius = r;
    arc.width = 2;
    arc.end_angle = 180;
    lv_draw_arc(layer, &arc);
    draw_shortcut_patch(layer, &bounds, x - 1, y + r - 2, 2, r >= 8 ? 4 : 3, 0, ink);
    draw_shortcut_patch(layer, &bounds, x - (r / 2 + 1), y + r + 1, r + 2, 2, 1, ink);
}

void system_ui_voice_refresh_shortcut_locked(system_ui_voice_t *voice)
{
    if (!voice || !voice->shortcut_label || !voice->ops.peek || !voice->shortcut_bottom) {
        return;
    }
    system_ui_voice_phase_t phase;
    esp_err_t err = voice->ops.peek(voice->ops.user_ctx, &phase);
    if (err == ESP_ERR_NOT_FINISHED) {
        return;
    }
    if (err != ESP_OK) {
        phase = SYSTEM_UI_VOICE_ENDED;
    }
    if (phase != voice->shortcut_phase) {
        voice->shortcut_phase = phase;
        update_text(voice->shortcut_label, shortcut_caption(voice, system_ui_voice_shortcut_metrics(voice).width));
        if (voice->shortcut_btn) {
            lv_obj_invalidate(voice->shortcut_btn);
        }
    }
}

void system_ui_voice_set_shortcut_hidden_locked(system_ui_voice_t *voice, bool hidden)
{
    if (voice && voice->shortcut_btn && voice->shortcut_bottom) {
        lv_obj_set_flag(voice->shortcut_btn, LV_OBJ_FLAG_HIDDEN, hidden);
    }
}

void system_ui_voice_shortcut_style_locked(system_ui_voice_t *voice, const system_ui_home_theme_t *theme,
                                           const system_ui_home_layout_t *layout)
{
    if (!voice || !voice->shortcut_btn || !voice->shortcut_label) {
        return;
    }
    lv_obj_t *button = voice->shortcut_btn;
    lv_obj_t *name = voice->shortcut_label;
    system_ui_voice_shortcut_metrics_t metrics = system_ui_voice_shortcut_metrics(voice);
    bool bottom_mode = metrics.bottom;
    system_ui_palette_t palette = system_ui_home_theme_palette(theme);
    bool scene = system_ui_home_theme_is_scene(theme);
    uint32_t bg = scene ? palette.accent : s_voice_dark_palette.primary;
    uint32_t ink = scene ? palette.accent_text : s_voice_dark_palette.ink;
    voice->shortcut_bottom = bottom_mode;
    voice->shortcut_ink = ink;
    lv_obj_set_style_bg_color(button, system_ui_color(bg), 0);
    lv_obj_set_style_text_color(name, system_ui_color(ink), 0);
    if (bottom_mode) {
        lv_obj_set_size(button, metrics.width, metrics.height);
        lv_obj_set_style_radius(button, metrics.height / 2, 0);
        lv_obj_align(button, LV_ALIGN_BOTTOM_MID, 0, -metrics.bottom_pad);
        lv_obj_set_width(name, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_left(name, metrics.mic_inset, 0);
        lv_label_set_text(name, shortcut_caption(voice, metrics.width));
        lv_obj_center(name);
        system_ui_voice_refresh_shortcut_locked(voice);
    } else {
        int32_t w = voice->env.width >= 360 ? 84 : 44;
        int32_t h = layout ? layout->status_h : lv_obj_get_style_height(button, 0);
        lv_obj_set_size(button, w, h);
        lv_obj_set_style_radius(button, h / 2, 0);
        lv_obj_align(button, LV_ALIGN_TOP_LEFT, layout ? layout->pad : 0, layout ? layout->header_y - 2 : 0);
        lv_obj_set_width(name, LV_PCT(100));
        lv_obj_set_style_pad_left(name, 0, 0);
        lv_label_set_text(name, shortcut_caption(voice, w));
        lv_obj_center(name);
        lv_obj_remove_flag(button, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_invalidate(button);
}

esp_err_t system_ui_voice_shortcut_create_locked(system_ui_voice_t *voice, lv_obj_t *parent,
                                                 int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (!voice || !parent) {
        return ESP_ERR_INVALID_ARG;
    }
    lv_obj_t *button = box(parent, w, h, s_voice_dark_palette.primary, h / 2);
    if (!button) {
        return ESP_ERR_NO_MEM;
    }
    lv_obj_set_pos(button, x, y);
    system_ui_apply_font(voice->env.fonts, button);
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    system_ui_add_click_feedback(button);
    lv_obj_t *name = label(button, s_voice_dark_palette.ink, LV_TEXT_ALIGN_CENTER);
    if (!name || !lv_obj_add_event_cb(button, pressed, LV_EVENT_CLICKED, voice) ||
            !lv_obj_add_event_cb(button, draw_shortcut_icon, LV_EVENT_DRAW_MAIN, voice)) {
        lv_obj_delete(button);
        return ESP_ERR_NO_MEM;
    }
    voice->shortcut_btn = button;
    voice->shortcut_label = name;
    voice->shortcut_phase = SYSTEM_UI_VOICE_ENDED;
    voice->shortcut_bottom = false;
    voice->shortcut_ink = s_voice_dark_palette.ink;
    lv_label_set_text(name, shortcut_caption(voice, w));
    lv_obj_center(name);
    return ESP_OK;
}

void system_ui_voice_shortcut_reset_locked(system_ui_voice_t *voice)
{
    if (!voice) {
        return;
    }
    voice->shortcut_btn = NULL;
    voice->shortcut_label = NULL;
}

// Reserve only the middle third of the top edge in overlay-capable Apps.
// Consume from first contact through release so even RAW games see no tap.
bool system_ui_voice_filter_touch(const display_service_touch_snapshot_t *snapshot, void *ctx)
{
    system_ui_voice_t *voice = ctx;
    if (!voice || !snapshot) {
        return false;
    }
    system_ui_voice_swipe_t *swipe = &voice->swipe;
    if (!snapshot->count) {
        bool captured = swipe->captured;
        *swipe = (system_ui_voice_swipe_t) {
            0
        };
        return captured;
    }
    const display_service_touch_point_t *point = &snapshot->points[0];
    int32_t width = (int32_t)voice->env.width;
    int32_t height = (int32_t)voice->env.height;
    if (!swipe->down) {
        swipe->down = true;
        swipe->start = (lv_point_t) {
            .x = point->x, .y = point->y
        };
        swipe->captured = voice->active && !voice->panel &&
                          display_service_has_exclusive_session() && !display_service_has_exclusive_raw_session_locked() &&
                          snapshot->count == 1 && point->x >= width / 3 && point->x < width * 2 / 3 &&
                          point->y < height * VOICE_SWIPE_EDGE_PCT / 100;
    }
    if (swipe->captured && !swipe->triggered && voice->active) {
        if (snapshot->count != 1 || abs(point->x - swipe->start.x) > width / 6) {
            swipe->triggered = true;
        } else if (point->y - swipe->start.y >= height * VOICE_SWIPE_DISTANCE_PCT / 100) {
            if (voice->env.on_open_request) {
                voice->env.on_open_request(voice->env.host_ctx);
            }
            swipe->triggered = true;
        }
    }
    return swipe->captured;
}

static void back(lv_event_t *e)
{
    system_ui_voice_panel_handle_t p = lv_event_get_user_data(e);
    p->request = VOICE_REQUEST_BACK;
    lv_timer_ready(p->timer);
}

// Share the secondary slot between compact pairing and returning to live captions.
static void layout_actions(system_ui_voice_panel_handle_t p, const char *secondary)
{
    if (!update_text(p->nav_label, secondary)) {
        return;
    }
    bool split = *secondary != '\0';
    lv_obj_set_flag(p->nav, LV_OBJ_FLAG_HIDDEN, !split);
    lv_obj_set_width(p->action, split ? p->usable - lv_obj_get_style_width(p->nav, 0) - p->gap :
                     system_ui_min_i32(p->usable, VOICE_ACTION_WIDTH));
    lv_obj_align(p->action, split ? LV_ALIGN_BOTTOM_RIGHT : LV_ALIGN_BOTTOM_MID, split ? -p->margin : 0, -p->gap);
}

static void navigation(system_ui_voice_panel_handle_t p)
{
    bool older = lv_obj_get_scroll_bottom(p->body) > p->gap;
    layout_actions(p, older ? caption(p->owner, p->narrow ? "最新" : "回到最新", "Latest") : "");
}

static void navigate(lv_event_t *e)
{
    system_ui_voice_panel_handle_t p = lv_event_get_user_data(e);
    if (p->frame.phase == SYSTEM_UI_VOICE_PAIRING && p->qr_valid) {
        p->show_qr = !p->show_qr;
        lv_timer_ready(p->timer);
        return;
    }
    int32_t bottom = lv_obj_get_scroll_y(p->body) + lv_obj_get_scroll_bottom(p->body);
    lv_obj_scroll_to_y(p->body, system_ui_max_i32(0, bottom), LV_ANIM_OFF);
    navigation(p);
}

static lv_obj_t *button(system_ui_voice_panel_handle_t p, int32_t w, int32_t h, uint32_t color, lv_event_cb_t cb)
{
    lv_obj_t *obj = box(p->page, w, h, color, h / 2);
    if (!obj || !lv_obj_add_event_cb(obj, cb, LV_EVENT_CLICKED, p)) {
        return NULL;
    }
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    system_ui_add_click_feedback(obj);
    return obj;
}

static bool header(system_ui_voice_panel_handle_t p, int32_t h)
{
    lv_obj_t *go_back = button(p, h, h, VOICE_PANEL, back);
    int32_t w = system_ui_min_i32(154, p->usable - h - p->gap);
    if (!p->narrow) {
        w = system_ui_min_i32(w, p->usable / 2);
    }
    lv_obj_t *chip = box(p->page, w, h, VOICE_INSET, h / 2);
    if (!go_back || !chip) {
        return false;
    }
    lv_obj_align(go_back, LV_ALIGN_TOP_LEFT, p->margin, p->gap);
    lv_obj_align(chip, LV_ALIGN_TOP_RIGHT, -p->margin, p->gap);
    lv_obj_t *arrow = label(go_back, VOICE_TEXT, LV_TEXT_ALIGN_CENTER);
    p->title = label(p->page, VOICE_TEXT, LV_TEXT_ALIGN_LEFT);
    int32_t mark = system_ui_clamp_i32(h / 5, 5, 10);
    p->dot = box(chip, mark, mark, VOICE_PRIMARY, mark);
    p->status = label(chip, VOICE_TEXT, LV_TEXT_ALIGN_CENTER);
    if (!arrow || !p->title || !p->dot || !p->status) {
        return false;
    }
    lv_obj_set_style_text_font(arrow, lv_font_get_default(), 0);
    lv_label_set_text(arrow, LV_SYMBOL_LEFT);
    lv_obj_center(arrow);
    int32_t title_width = p->usable - h - w - 2 * p->gap;
    if (title_width < 40) {
        lv_obj_add_flag(p->title, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_set_width(p->title, title_width);
        lv_label_set_long_mode(p->title, LV_LABEL_LONG_CLIP);
        lv_label_set_text(p->title, panel_title(p, title_width));
        lv_obj_set_pos(p->title, p->margin + h + p->gap, p->gap + (h - lv_font_get_line_height(p->text_font)) / 2);
    }
    if (p->small_font) {
        lv_obj_set_style_text_font(p->status, p->small_font, 0);
    }
    int32_t inset = 2 * mark;
    if (w < 100) {
        lv_obj_add_flag(p->dot, LV_OBJ_FLAG_HIDDEN);
        inset = 0;
    }
    lv_obj_align(p->dot, LV_ALIGN_LEFT_MID, inset, 0);
    lv_obj_set_width(p->status, w - 2 * inset - p->gap);
    lv_label_set_long_mode(p->status, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(p->status, caption(p->owner, "正在连接", "Connecting"));
    lv_obj_align(p->status, LV_ALIGN_CENTER, inset / 2, 0);
    return true;
}

static bool footer(system_ui_voice_panel_handle_t p, int32_t h)
{
    int32_t w = (p->usable - p->gap) * (p->narrow ? 50 : 42) / 100;
    p->nav = button(p, w, h, VOICE_PANEL, navigate);
    p->action = button(p, system_ui_min_i32(p->usable, VOICE_ACTION_WIDTH), h, VOICE_TEXT, pressed);
    if (!p->nav || !p->action) {
        return false;
    }
    lv_obj_align(p->nav, LV_ALIGN_BOTTOM_LEFT, p->margin, -p->gap);
    lv_obj_add_flag(p->nav, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(p->action, LV_ALIGN_BOTTOM_MID, 0, -p->gap);
    lv_obj_set_flex_flow(p->action, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(p->action, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(p->action, p->gap, 0);
    p->nav_label = label(p->nav, VOICE_ACCENT, LV_TEXT_ALIGN_CENTER);
    p->stop = box(p->action, h / 3, h / 3, VOICE_STOP, h / 12);
    p->action_label = label(p->action, VOICE_INK, LV_TEXT_ALIGN_CENTER);
    if (!p->nav_label || !p->stop || !p->action_label) {
        return false;
    }
    lv_obj_remove_flag(p->stop, LV_OBJ_FLAG_CLICKABLE);
    if (p->owner->env.width < 320) {
        lv_obj_add_flag(p->stop, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_width(p->action_label, LV_SIZE_CONTENT);
    lv_label_set_text(p->action_label, end_caption(p));
    lv_label_set_long_mode(p->nav_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_center(p->nav_label);
    return true;
}

static bool empty_state(system_ui_voice_panel_handle_t p, int32_t h)
{
    static const uint8_t heights[] = {21, 49, 76, 43, 100, 64, 30};
    lv_obj_set_flex_flow(p->empty, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(p->empty, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(p->empty, p->gap, 0);
    int32_t wave_h = system_ui_min_i32(80, h / 3);
    p->wave = box(p->empty, 2 * wave_h, wave_h, VOICE_BASE, 0);
    p->prompt = label(p->empty, VOICE_TEXT, LV_TEXT_ALIGN_CENTER);
    p->hint = label(p->empty, VOICE_MUTED, LV_TEXT_ALIGN_CENTER);
    if (!p->wave || !p->prompt || !p->hint) {
        return false;
    }
    if (p->small_font) {
        lv_obj_set_style_text_font(p->hint, p->small_font, 0);
    }
    lv_label_set_text(p->prompt, caption(p->owner, "正在连接", "Connecting"));
    lv_obj_add_flag(p->hint, LV_OBJ_FLAG_HIDDEN);
    int32_t width = system_ui_max_i32(3, wave_h / 7);
    for (int i = 0; i < (int)sizeof(heights); ++i) {
        lv_obj_t *bar = box(p->wave, width, wave_h * heights[i] / 100, VOICE_PRIMARY, width / 2);
        if (!bar) {
            return false;
        }
        lv_obj_align(bar, LV_ALIGN_CENTER, (i - 3) * (width + width / 2), 0);
    }
    return true;
}

static bool create_page(system_ui_voice_panel_handle_t p)
{
    const system_ui_voice_t *voice = p->owner;
    const system_ui_fonts_t *fonts = voice->env.fonts;
    int32_t side = system_ui_short_side_from(voice->env.width, voice->env.height);
    p->gap = system_ui_clamp_i32(side / 36, 5, 16);
    p->margin = system_ui_max_i32(p->gap * 3 / 2, ((int32_t)voice->env.width - VOICE_READING_WIDTH) / 2);
    p->usable = (int32_t)voice->env.width - 2 * p->margin;
    p->narrow = voice->env.width < 230;
    p->text_font = system_ui_fonts_body(fonts, false);
#if LV_USE_TINY_TTF
    if (fonts && fonts->asset.bytes) {
        int32_t size = side < VOICE_COMPACT_SIDE ? VOICE_COMPACT_FONT_SIZE : VOICE_SMALL_FONT_SIZE;
        p->small_font = lv_tiny_ttf_create_data_ex(fonts->asset.bytes, fonts->asset.size, size,
                                                   LV_FONT_KERNING_NORMAL, VOICE_FONT_CACHE);
        if (p->small_font && side < VOICE_COMPACT_SIDE) {
            p->text_font = p->small_font;
        }
    }
#endif
    int32_t line = lv_font_get_line_height(p->text_font);
    int32_t top = system_ui_max_i32(line + p->gap, system_ui_clamp_i32(side / 10, 34, 52));
    int32_t bottom = top + p->gap / 2;
    int32_t body_h = (int32_t)voice->env.height - top - bottom - 4 * p->gap;
    p->page = box(lv_layer_sys(), LV_PCT(100), LV_PCT(100), VOICE_BASE, 0);
    if (!p->page || body_h < line) {
        return false;
    }
    lv_obj_add_flag(p->page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_font(p->page, p->text_font, 0);
    p->body = box(p->page, p->usable, body_h, VOICE_BASE, 0);
    p->empty = box(p->page, p->usable, body_h, VOICE_BASE, 0);
    if (!p->body || !p->empty || !header(p, top) || !footer(p, bottom) || !empty_state(p, body_h)) {
        return false;
    }
    lv_obj_set_pos(p->body, p->margin, top + 2 * p->gap);
    lv_obj_set_pos(p->empty, p->margin, top + 2 * p->gap);
    lv_obj_add_flag(p->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(p->body, LV_OBJ_FLAG_SCROLL_CHAIN | LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_scroll_dir(p->body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(p->body, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_bg_color(p->body, system_ui_color(VOICE_MUTED), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(p->body, LV_OPA_70, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(p->body, 3, LV_PART_SCROLLBAR);
    return true;
}

static const char *work_caption(const system_ui_voice_t *voice, system_ui_voice_work_t phase, bool task)
{
    switch (phase) {
    case SYSTEM_UI_WORK_RUNNING:    return task ? caption(voice, "后台处理中", "Running") : caption(voice, "执行中", "Running");
    case SYSTEM_UI_WORK_BACKGROUND: return caption(voice, "已转后台", "Background");
    case SYSTEM_UI_WORK_CANCELLING: return caption(voice, "正在取消", "Cancelling");
    case SYSTEM_UI_WORK_DONE:       return caption(voice, "已完成", "Done");
    case SYSTEM_UI_WORK_CANCELLED:  return caption(voice, "已取消", "Cancelled");
    case SYSTEM_UI_WORK_TIMEOUT:    return caption(voice, "已超时", "Timed out");
    case SYSTEM_UI_WORK_UNKNOWN:    return caption(voice, "结果未确认", "Unconfirmed");
    default:                        return caption(voice, "执行失败", "Failed");
    }
}

static const char *tool_caption(const system_ui_voice_t *voice, const char *name)
{
    if (!strcmp(name, "agent")) {
        return "ESP-Claw Agent";
    }
    if (!strcmp(name, "apps")) {
        return caption(voice, "应用", "Apps");
    }
    return name;
}

static void delete_row(voice_row_t *row)
{
    if (row->user) {
        lv_obj_delete(row->user);
    }
    if (row->tool) {
        lv_obj_delete(row->tool);
    }
    if (row->reply) {
        lv_obj_delete(row->reply);
    }
    free(row->tool_name);
    memset(row, 0, sizeof(*row));
}

static void delete_rows(system_ui_voice_panel_handle_t p)
{
    for (size_t i = 0; i < SYSTEM_UI_VOICE_TURNS; ++i) {
        delete_row(&p->rows[i]);
    }
    delete_row(&p->task);
}

static bool bubble(system_ui_voice_panel_handle_t p, lv_obj_t **slot, bool user, const char *text)
{
    if (!*text || (*slot && !strcmp(lv_label_get_text(*slot), text))) {
        return true;
    }
    int32_t pad = p->gap;
    if (!*slot) {
        *slot = label(p->body, user ? VOICE_INK : VOICE_TEXT, LV_TEXT_ALIGN_LEFT);
        if (!*slot) {
            return false;
        }
        lv_obj_set_style_bg_color(*slot, system_ui_color(user ? VOICE_PRIMARY : VOICE_PANEL), 0);
        lv_obj_set_style_bg_opa(*slot, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(*slot, pad * 3 / 2, 0);
        lv_obj_set_style_pad_hor(*slot, pad, 0);
        lv_obj_set_style_pad_ver(*slot, pad * 2 / 3, 0);
    }
    int32_t w = p->usable - 3 * pad;
    // Short lines hug their text. LVGL wraps and measures long ones only once.
    if (strlen(text) <= (size_t)w / 2 && !strchr(text, '\n')) {
        lv_point_t size;
        lv_text_get_size(&size, text, p->text_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int32_t natural = size.x + 2 * pad + 1;
        if (natural <= p->usable - pad) {
            // Allow one extra glyph before wrapping a short line.
            w = natural;
        } else if (natural < w + 4 * pad) {
            // Leave room for a few words on the second line.
            w -= 3 * pad;
        }
    }
    lv_obj_set_width(*slot, w);
    lv_obj_set_x(*slot, user ? p->usable - w : 0);
    lv_label_set_text(*slot, text);
    return true;
}

static bool work_label(system_ui_voice_panel_handle_t p, voice_row_t *row, const char *name,
                       system_ui_voice_work_t phase, bool task)
{
    if (!row->tool) {
        row->tool = label(p->body, VOICE_MUTED, LV_TEXT_ALIGN_LEFT);
        if (!row->tool) {
            return false;
        }
        if (p->small_font) {
            lv_obj_set_style_text_font(row->tool, p->small_font, 0);
        }
        lv_obj_set_style_pad_hor(row->tool, p->gap / 2, 0);
    }
    char line[128];
    snprintf(line, sizeof(line), "%s  ·  %s", name, work_caption(p->owner, phase, task));
    if (update_text(row->tool, line)) {
        uint32_t color = phase >= SYSTEM_UI_WORK_TIMEOUT ? VOICE_DANGER : task ? VOICE_ACCENT : VOICE_MUTED;
        lv_obj_set_style_text_color(row->tool, system_ui_color(color), 0);
    }
    return true;
}

static int32_t place(const voice_row_t *row, int32_t y, int32_t gap)
{
    lv_obj_t *items[] = {row->user, row->tool, row->reply};
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); ++i) {
        if (items[i]) {
            lv_obj_set_y(items[i], y);
            y += lv_obj_get_height(items[i]) + gap;
        }
    }
    return y;
}

static void relayout(system_ui_voice_panel_handle_t p)
{
    // Resolve wrapping before positioning. Revision order need not equal turn order.
    lv_obj_update_layout(p->body);
    uint32_t first = p->frame.first;
    int32_t y = 0;
    if (p->task_id && (!first || p->task.id < first)) {
        y = place(&p->task, y, p->gap);
    }
    for (uint32_t i = 0; first && i < SYSTEM_UI_VOICE_TURNS && first + i <= p->latest; ++i) {
        uint32_t id = first + i;
        voice_row_t *row = &p->rows[id % SYSTEM_UI_VOICE_TURNS];
        if (row->id == id) {
            y = place(row, y, p->gap);
        }
        if (p->task_id && p->task.id == id) {
            y = place(&p->task, y, p->gap);
        }
    }
    lv_obj_update_layout(p->body);
}

static bool task_label(system_ui_voice_panel_handle_t p)
{
    char title[40];
    snprintf(title, sizeof(title), "%s #%" PRIu32, caption(p->owner, "任务", "Task"), p->task_id);
    return work_label(p, &p->task, title, p->task_phase, true);
}

static const char *undelivered_caption(const system_ui_voice_t *voice)
{
    return caption(voice, "结果无法送达，请先核实再重试", "Result unavailable. Check before retrying.");
}

static bool translate_work(system_ui_voice_panel_handle_t p)
{
    // The service only delivers changed turns. Keep their original text and cursor.
    for (size_t i = 0; i < SYSTEM_UI_VOICE_TURNS; ++i) {
        voice_row_t *row = &p->rows[i];
        if (row->tool_name && !work_label(p, row, tool_caption(p->owner, row->tool_name), row->tool_phase, false)) {
            return false;
        }
    }
    if (!p->task_id) {
        return true;
    }
    if (p->frame.task_undelivered && !bubble(p, &p->task.reply, false, undelivered_caption(p->owner))) {
        return false;
    }
    return task_label(p);
}

static bool messages(system_ui_voice_panel_handle_t p, bool translate)
{
    const system_ui_voice_snapshot_t *f = &p->frame;
    bool task_changed = p->task_id != f->background_task || p->task_phase != f->task_phase;
    if (!translate && !f->turn && !task_changed) {
        return true;
    }
    lv_obj_t *body = p->body;
    bool following = !lv_obj_is_scrolling(body) && lv_obj_get_scroll_bottom(body) <= p->gap;
    int32_t pos = lv_obj_get_scroll_y(body);
    for (size_t i = 0; i < SYSTEM_UI_VOICE_TURNS; ++i) {
        if (p->rows[i].id && p->rows[i].id < f->first) {
            delete_row(&p->rows[i]);
        }
    }
    if (p->task_id != f->background_task) {
        delete_row(&p->task);
    }
    // Anchor to a surviving bubble, including when a tool edits a prior turn.
    lv_obj_t *anchor = NULL;
    int32_t offset = 0;
    for (uint32_t i = 0; !following && i < lv_obj_get_child_count(body); ++i) {
        lv_obj_t *item = lv_obj_get_child(body, i);
        int32_t dy = pos - lv_obj_get_y(item);
        if (dy >= 0 && (!anchor || dy < offset)) {
            anchor = item;
            offset = dy;
        }
    }
    if (translate) {
        if (!translate_work(p)) {
            return false;
        }
    } else if (f->turn) {
        voice_row_t *row = &p->rows[f->turn % SYSTEM_UI_VOICE_TURNS];
        row->id = f->turn;
        if (f->turn > p->latest) {
            p->latest = f->turn;
        }
        if (!bubble(p, &row->user, true, f->user) || !bubble(p, &row->reply, false, f->reply)) {
            return false;
        }
        if (*f->tool) {
            if (!row->tool_name || strcmp(row->tool_name, f->tool)) {
                char *name = strdup(f->tool);
                if (!name) {
                    return false;
                }
                free(row->tool_name);
                row->tool_name = name;
            }
            row->tool_phase = f->tool_phase;
            if (!work_label(p, row, tool_caption(p->owner, f->tool), f->tool_phase, false)) {
                return false;
            }
        }
    }
    if (task_changed) {
        if (p->task_id != f->background_task) {
            p->task.id = p->latest;
        }
        p->task_id = f->background_task;
        p->task_phase = f->task_phase;
        if (p->task_id) {
            const char *text = f->task_undelivered ? undelivered_caption(p->owner) : f->result;
            if (!task_label(p) || !bubble(p, &p->task.reply, false, text)) {
                return false;
            }
        }
    }
    relayout(p);
    int32_t limit = system_ui_max_i32(0, lv_obj_get_scroll_y(body) + lv_obj_get_scroll_bottom(body));
    int32_t target = following ? limit : anchor ? lv_obj_get_y(anchor) + offset : 0;
    target = system_ui_clamp_i32(target, 0, limit);
    if (target != lv_obj_get_scroll_y(body)) {
        lv_obj_scroll_to_y(body, target, LV_ANIM_OFF);
    }
    return true;
}

// The instructions scroll independently of the code so a phone user can
// still read it after scanning. Very short displays scroll the whole guide.
static bool create_binding_guide(system_ui_voice_panel_handle_t p)
{
    int32_t height = lv_obj_get_style_height(p->empty, 0);
    bool columns = p->usable >= VOICE_BINDING_COLUMNS_WIDTH;
    const lv_font_t *font = p->small_font ? p->small_font : p->text_font;
    p->guide = box(p->page, p->usable, height, VOICE_BASE, 0);
    if (!p->guide) {
        return false;
    }
    lv_obj_set_pos(p->guide, p->margin, lv_obj_get_style_y(p->empty, 0));
    lv_obj_set_flex_flow(p->guide, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(p->guide, p->gap, 0);
    lv_obj_set_style_text_font(p->guide, font, 0);
    lv_obj_t *steps = box(p->guide, LV_PCT(100), LV_SIZE_CONTENT, VOICE_BASE, 0);
    lv_obj_t *card = box(p->guide, LV_PCT(100), LV_SIZE_CONTENT, VOICE_INSET, p->gap);
    if (!steps || !card) {
        return false;
    }
    lv_obj_t *scroll = p->guide;
    if (height >= 5 * lv_font_get_line_height(font) + 3 * p->gap) {
        lv_obj_set_height(steps, 0);
        lv_obj_set_flex_grow(steps, 1);
        scroll = steps;
    }
    p->binding_scroll = scroll;
    lv_obj_add_flag(scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_flex_flow(steps, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(steps, p->gap, 0);
    p->binding_intro = label(steps, VOICE_TEXT, LV_TEXT_ALIGN_LEFT);
    lv_obj_t *row = box(steps, LV_PCT(100), LV_SIZE_CONTENT, VOICE_BASE, 0);
    if (!p->binding_intro || !row) {
        return false;
    }
    lv_obj_set_flag(p->binding_intro, LV_OBJ_FLAG_HIDDEN, !columns);
    lv_obj_set_flex_flow(row, columns ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(row, p->gap, 0);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *instructions = box(row, columns ? 0 : LV_PCT(100), LV_SIZE_CONTENT, VOICE_BASE, 0);
    if (!instructions) {
        return false;
    }
    if (columns) {
        lv_obj_set_flex_grow(instructions, 1);
    }
    lv_obj_set_flex_flow(instructions, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(instructions, p->gap / 2, 0);
    p->binding_login = label(instructions, VOICE_TEXT, LV_TEXT_ALIGN_LEFT);
    p->binding_url = label(instructions, VOICE_ACCENT, LV_TEXT_ALIGN_LEFT);
    p->binding_note = label(instructions, VOICE_MUTED, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_ver(card, p->gap / 2, 0);
    p->binding_enter = label(card, VOICE_MUTED, LV_TEXT_ALIGN_CENTER);
    p->binding_code = label(card, VOICE_TEXT, LV_TEXT_ALIGN_CENTER);
    if (!p->binding_login || !p->binding_url || !p->binding_note || !p->binding_enter || !p->binding_code) {
        return false;
    }
    lv_obj_add_flag(p->binding_url, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->binding_note, LV_OBJ_FLAG_HIDDEN);
#if LV_USE_TINY_TTF
    if (columns && !p->code_font && p->owner->env.fonts && p->owner->env.fonts->asset.bytes) {
        p->code_font = lv_tiny_ttf_create_data_ex(p->owner->env.fonts->asset.bytes, p->owner->env.fonts->asset.size, VOICE_BINDING_CODE_SIZE,
                                                  LV_FONT_KERNING_NORMAL, VOICE_FONT_CACHE);
    }
#endif
    lv_obj_set_style_text_font(p->binding_code, p->code_font ? p->code_font : p->text_font, 0);
    lv_obj_set_style_text_letter_space(p->binding_code, p->gap / 2, 0);
#if LV_USE_QRCODE
    p->qr = lv_qrcode_create(row);
    if (p->qr) {
        int32_t qr_side = system_ui_min_i32(VOICE_BINDING_QR_SIDE, p->usable);
        if (!columns && scroll == steps) {
            qr_side = system_ui_min_i32(qr_side, height - 2 * lv_font_get_line_height(font) - 3 * p->gap);
        }
        lv_qrcode_set_size(p->qr, qr_side);
        lv_qrcode_set_dark_color(p->qr, lv_color_black());
        lv_qrcode_set_light_color(p->qr, lv_color_white());
        lv_qrcode_set_quiet_zone(p->qr, true);
        lv_obj_add_flag(p->qr, LV_OBJ_FLAG_HIDDEN);
        if (columns) {
            lv_obj_move_to_index(p->qr, 0);
        }
    }
#endif
    return true;
}

static bool show_binding_guide(system_ui_voice_panel_handle_t p)
{
    if (!p->guide && !p->guide_failed && !create_binding_guide(p)) {
        if (p->guide) {
            lv_obj_delete(p->guide);
            p->guide = NULL;
        }
        p->guide_failed = true;
    }
    if (!p->guide) {
        return false;
    }
    const system_ui_voice_snapshot_t *f = &p->frame;
    bool url_changed = update_text(p->binding_url, f->activation_url);
#if LV_USE_QRCODE
    if (url_changed && p->qr) {
        p->qr_valid = *f->activation_url && lv_qrcode_update(p->qr, f->activation_url, strlen(f->activation_url)) == LV_RESULT_OK;
    }
#else
    (void)url_changed;
#endif
    bool compact = p->usable < VOICE_BINDING_COLUMNS_WIDTH;
    if (p->qr) {
        lv_obj_set_flag(p->qr, LV_OBJ_FLAG_HIDDEN, !p->qr_valid || (compact && !p->show_qr));
    }
    lv_obj_set_flag(lv_obj_get_parent(p->binding_login), LV_OBJ_FLAG_HIDDEN, compact && p->show_qr && p->qr_valid);
    if (compact) {
        const char *nav = p->qr_valid ? (p->show_qr ? caption(p->owner, "步骤", "Steps") : caption(p->owner, "扫码", "Scan")) : "";
        if (strcmp(lv_label_get_text(p->nav_label), nav)) {
            layout_actions(p, nav);
            lv_obj_scroll_to_y(p->binding_scroll, 0, LV_ANIM_OFF);
        }
    } else {
        update_text(p->binding_intro, caption(p->owner, "把设备添加到你的账号，就可以和小智对话。",
                                              "Link this device to your account to talk to Xiaozhi."));
    }
    update_text(p->binding_enter, compact ? caption(p->owner, "点「添加设备」", "Add device") :
                caption(p->owner, "2. 点「添加设备」，输入激活码", "2. Select Add device and enter this code"));
    update_text(p->binding_login, compact ? caption(p->owner, "手机登录控制台", "Sign in on your phone") :
                p->qr_valid ? caption(p->owner, "1. 用手机扫码或打开网址登录", "1. Scan or open this address to sign in") :
                caption(p->owner, "1. 在手机上登录服务商控制台", "1. Sign in to your service console"));
    update_text(p->binding_note, strcmp(f->activation_hint, f->activation_url) ? f->activation_hint : "");
    update_text(p->binding_code, *f->activation_code ? f->activation_code : caption(p->owner, "正在获取…", "Getting code…"));
    lv_obj_remove_flag(p->guide, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->empty, LV_OBJ_FLAG_HIDDEN);
    return true;
}

static void hide_binding_guide(system_ui_voice_panel_handle_t p)
{
    if (p->guide && !lv_obj_has_flag(p->guide, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(p->guide, LV_OBJ_FLAG_HIDDEN);
        layout_actions(p, "");
    }
}

static void show_notice(system_ui_voice_panel_handle_t p, esp_err_t err)
{
    hide_binding_guide(p);
    if (!p->notice) {
        p->notice = true;
        p->notice_since = lv_tick_get();
        p->notice_error = err;
    }
    const char *hint = caption(p->owner, "请检查网络后重试", "Check your connection");
    const char *state = caption(p->owner, "连接失败", "Error");
    if (err == ESP_ERR_NOT_SUPPORTED) {
        state = caption(p->owner, "未开启", "Disabled");
        hint = caption(p->owner, "请在设备网页的「服务」中开启小智语音", "Enable Xiaozhi in Services");
    } else if (err == ESP_ERR_INVALID_STATE) {
        hint = caption(p->owner, "暂时无法连接，请稍后重试", "Please try again shortly");
    } else if (err == ESP_ERR_TIMEOUT) {
        state = caption(p->owner, "对话超时", "Timed out");
    } else if (err == ESP_ERR_NO_MEM) {
        state = caption(p->owner, "内存不足", "Memory");
        hint = caption(p->owner, "请关闭其他任务后重试", "Close other tasks and retry");
    }
    lv_obj_set_style_bg_color(p->dot, system_ui_color(VOICE_DANGER), 0);
    lv_obj_add_flag(p->wave, LV_OBJ_FLAG_HIDDEN);
    layout_actions(p, "");
    lv_obj_add_flag(p->stop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(p->empty, LV_OBJ_FLAG_HIDDEN);
    update_text(p->status, state);
    update_text(p->prompt, hint);
    update_text(p->hint, "");
    update_text(p->action_label, caption(p->owner, "返回", "Back"));
}

static void controls(system_ui_voice_panel_handle_t p)
{
    bool review = p->frame.phase >= SYSTEM_UI_VOICE_ENDED;
    const char *action = review ? caption(p->owner, p->narrow ? "开始" : "新对话", "New") : end_caption(p);
    bool binding = p->frame.phase == SYSTEM_UI_VOICE_PAIRING || p->frame.phase == SYSTEM_UI_VOICE_BOUND ||
                   p->frame.phase == SYSTEM_UI_VOICE_BINDING_FAILED;
    if (p->frame.phase == SYSTEM_UI_VOICE_PAIRING) {
        action = p->narrow ? caption(p->owner, "稍后", "Later") : caption(p->owner, "稍后绑定", "Later");
    } else if (p->frame.phase == SYSTEM_UI_VOICE_BOUND) {
        action = caption(p->owner, "开始对话", "Start talking");
    } else if (p->frame.phase == SYSTEM_UI_VOICE_BINDING_FAILED) {
        action = caption(p->owner, "重新获取激活码", "Get a new code");
    }
    if (update_text(p->action_label, action)) {
        bool later = p->frame.phase == SYSTEM_UI_VOICE_PAIRING;
        lv_obj_set_style_bg_color(p->action, system_ui_color(later ? VOICE_PANEL : review ? VOICE_PRIMARY : VOICE_TEXT), 0);
        lv_obj_set_style_text_color(p->action_label, system_ui_color(later ? VOICE_TEXT : VOICE_INK), 0);
        if (review || binding || p->owner->env.width < 320) {
            lv_obj_add_flag(p->stop, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(p->stop, LV_OBJ_FLAG_HIDDEN);
        }
    }
    uint32_t color = p->frame.phase == SYSTEM_UI_VOICE_FAILED ? VOICE_DANGER : review ? VOICE_MUTED : VOICE_PRIMARY;
    lv_obj_set_style_bg_color(p->dot, system_ui_color(color), 0);
    if (!lv_obj_has_flag(p->title, LV_OBJ_FLAG_HIDDEN)) {
        const char *title = panel_title(p, lv_obj_get_style_width(p->title, 0));
        if (p->generation && !review && !p->owned) {
            title = p->usable >= VOICE_BINDING_COLUMNS_WIDTH ? caption(p->owner, "小智 · 共享", "Shared") : caption(p->owner, "共享", "AI");
        }
        update_text(p->title, binding ? caption(p->owner, "绑定小智", "Link Xiaozhi") : title);
    }
}

static void empty_message(system_ui_voice_panel_handle_t p, const char *prompt, const char *hint)
{
    layout_actions(p, "");
    lv_obj_remove_flag(p->empty, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->wave, LV_OBJ_FLAG_HIDDEN);
    update_text(p->prompt, prompt);
    update_text(p->hint, hint);
}

static void present(system_ui_voice_panel_handle_t p, bool translate)
{
    static const struct {
        const char *zh, *en;
    } phases[] = {
        [SYSTEM_UI_VOICE_CONNECTING] = {"正在连接", "Connecting"},
        [SYSTEM_UI_VOICE_PAIRING] = {"等待手机绑定", "Waiting for you"},
        [SYSTEM_UI_VOICE_LISTENING] = {"正在听", "Listening"},
        [SYSTEM_UI_VOICE_WAITING] = {"等待回答", "Thinking"},
        [SYSTEM_UI_VOICE_TOOL] = {"调用工具", "Using tool"},
        [SYSTEM_UI_VOICE_SPEAKING] = {"正在说话", "Speaking"},
        [SYSTEM_UI_VOICE_STOPPING] = {"正在结束", "Ending"},
        [SYSTEM_UI_VOICE_BOUND] = {"已绑定", "Linked"},
        [SYSTEM_UI_VOICE_BINDING_FAILED] = {"绑定未完成", "Not linked"},
        [SYSTEM_UI_VOICE_ENDED] = {"已结束", "Ended"},
        [SYSTEM_UI_VOICE_FAILED] = {"连接失败", "Error"},
    };
    const system_ui_voice_snapshot_t *f = &p->frame;
    if (!p->out_of_memory && !messages(p, translate)) {
        p->out_of_memory = true;
    }
    const char *status = caption(p->owner, phases[f->phase].zh, phases[f->phase].en);
    if (f->phase == SYSTEM_UI_VOICE_PAIRING && p->usable < VOICE_BINDING_COLUMNS_WIDTH) {
        status = caption(p->owner, "待绑定", "Pairing");
    }
    if (f->phase == SYSTEM_UI_VOICE_FAILED) {
        if (f->error == ESP_ERR_TIMEOUT) {
            status = caption(p->owner, "对话超时", "Timed out");
        } else if (f->error == ESP_ERR_NO_MEM) {
            status = caption(p->owner, "内存不足", "Memory");
        }
    }
    if (p->restart_failed && lv_tick_elaps(p->notice_since) < VOICE_NOTICE_MS) {
        status = caption(p->owner, "启动失败", "Start failed");
    } else {
        p->restart_failed = false;
    }
    if (update_text(p->status, status) || translate) {
        controls(p);
    }
    if (f->phase == SYSTEM_UI_VOICE_PAIRING) {
        if (!show_binding_guide(p)) {
            empty_message(p, *f->activation_code ? f->activation_code : caption(p->owner, "等待激活码", "Waiting for code"),
                          *f->activation_url ? f->activation_url : f->activation_hint);
        }
        return;
    }
    hide_binding_guide(p);
    if (f->phase == SYSTEM_UI_VOICE_BOUND) {
        empty_message(p, caption(p->owner, "设备已绑定", "Device linked"),
                      caption(p->owner, "点「开始对话」就可以和小智说话了", "Tap Start talking when you’re ready."));
    } else if (f->phase == SYSTEM_UI_VOICE_BINDING_FAILED) {
        const char *hint = !(p->owner->env.network && p->owner->env.network->sta_connected) ? caption(p->owner, "请先连接 Wi-Fi，再重新获取激活码", "Reconnect to Wi-Fi, then get a new code.") :
                           f->error == ESP_ERR_TIMEOUT ? caption(p->owner, "等待已超时，请重新获取激活码", "Time ran out. Get a new code to try again.") :
                           caption(p->owner, "请检查服务连接，再重新获取激活码", "Check the connection and get a new code.");
        empty_message(p, caption(p->owner, "还没完成绑定", "Binding is incomplete"), hint);
    } else if (f->phase == SYSTEM_UI_VOICE_FAILED && !(p->owner->env.network && p->owner->env.network->sta_connected)) {
        empty_message(p, caption(p->owner, "设备未联网", "Device offline"), caption(p->owner, "请先连接 Wi-Fi，再开始对话", "Reconnect to Wi-Fi, then try again."));
    } else if (f->subtitles_unavailable || p->out_of_memory) {
        empty_message(p, caption(p->owner, "内存不足，暂时无法显示字幕", "Subtitles unavailable"), "");
    } else if (p->latest || p->task_id) {
        lv_obj_add_flag(p->empty, LV_OBJ_FLAG_HIDDEN);
        navigation(p);
    } else if (f->phase >= SYSTEM_UI_VOICE_ENDED) {
        empty_message(p, f->phase == SYSTEM_UI_VOICE_ENDED ? caption(p->owner, "对话已结束", "Conversation ended") : status,
                      caption(p->owner, "点击下方开始新对话", "Tap below to start again"));
    } else {
        lv_obj_remove_flag(p->empty, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(p->wave, LV_OBJ_FLAG_HIDDEN);
        bool listening = f->phase == SYSTEM_UI_VOICE_LISTENING;
        update_text(p->prompt, listening ? caption(p->owner, "请说话", "Speak now") : status);
        update_text(p->hint, listening && !p->narrow ? caption(p->owner, "说完稍停，小智就会回答", "Pause for a reply") : "");
    }
}

void system_ui_voice_language_locked(system_ui_voice_t *voice)
{
    if (!voice) {
        return;
    }
    lv_obj_t *name = voice->shortcut_label;
    if (name) {
        update_text(name, shortcut_caption(voice, lv_obj_get_style_width(lv_obj_get_parent(name), 0)));
    }
    system_ui_voice_panel_handle_t p = voice->panel;
    if (!p) {
        return;
    }
    if (p->notice) {
        if (!lv_obj_has_flag(p->title, LV_OBJ_FLAG_HIDDEN)) {
            update_text(p->title, panel_title(p, lv_obj_get_style_width(p->title, 0)));
        }
        show_notice(p, p->notice_error);
    } else {
        present(p, true);
    }
}

void system_ui_voice_delete_locked(system_ui_voice_t *voice)
{
    if (!voice || !voice->panel) {
        return;
    }
    system_ui_voice_panel_handle_t p = voice->panel;
    if (p->timer) {
        lv_timer_delete(p->timer);
        p->timer = NULL;
    }
    delete_rows(p);
    if (p->page) {
        lv_obj_delete(p->page);
        p->page = NULL;
    }
#if LV_USE_TINY_TTF
    if (p->code_font) {
        lv_tiny_ttf_destroy(p->code_font);
        p->code_font = NULL;
    }
    if (p->small_font) {
        lv_tiny_ttf_destroy(p->small_font);
        p->small_font = NULL;
    }
#endif
    voice->panel = NULL;
    if (voice->env.on_visibility_change) {
        voice->env.on_visibility_change(voice->env.host_ctx);
    }
    free(p);
    display_service_set_modal_touch_locked(false);
}

void system_ui_voice_dismiss_locked(system_ui_voice_t *voice, uint32_t generation)
{
    if (voice && generation && voice->panel && voice->panel->generation == generation) {
        system_ui_voice_delete_locked(voice);
    }
}

// Clear the viewport only after a *new* session is admitted. End, a failed
// retry, or a final task update must not throw away the reader's place.
static void reset_history(system_ui_voice_panel_handle_t p)
{
    hide_binding_guide(p);
    if (p->guide) {
        lv_obj_delete(p->guide);
        p->guide = NULL;
        p->qr = NULL;
    }
    p->guide_failed = p->qr_valid = p->show_qr = false;
    delete_rows(p);
    lv_obj_scroll_to_y(p->body, 0, LV_ANIM_OFF);
    memset(&p->frame, 0, sizeof(p->frame));
    p->latest = p->task_id = 0;
    p->task_phase = SYSTEM_UI_WORK_NONE;
    p->out_of_memory = false;
    navigation(p);
}

static bool handle_request(system_ui_voice_panel_handle_t p, const system_ui_voice_config_t *ops)
{
    voice_request_t request = p->request;
    if (request == VOICE_REQUEST_START) {
        uint32_t generation = 0;
        bool owned = false;
        esp_err_t err = ops->open(ops->user_ctx, &generation, &owned);
        if (err == ESP_ERR_NOT_FINISHED) {
            return false;
        }
        p->request = VOICE_REQUEST_NONE;
        if (err != ESP_OK) {
            if (!p->generation) {
                show_notice(p, err);
            } else {
                p->restart_failed = true;
                p->notice_since = lv_tick_get();
            }
            return false;
        }
        p->restart_failed = false;
        if (p->generation != generation) {
            reset_history(p);
        }
        p->generation = generation;
        p->owned = owned;
        controls(p);
    } else if (request == VOICE_REQUEST_END || request == VOICE_REQUEST_LATER || request == VOICE_REQUEST_BACK) {
        // End includes a shared session. Back releases only a session started here.
        bool active = p->generation && p->frame.phase < SYSTEM_UI_VOICE_STOPPING;
        if (active && (request != VOICE_REQUEST_BACK || p->owned)) {
            esp_err_t err = ops->end(ops->user_ctx, p->generation);
            if (err == ESP_ERR_NOT_FINISHED) {
                return false;
            }
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(SYSTEM_UI_TAG, "End conversation failed: %s", esp_err_to_name(err));
                p->request = VOICE_REQUEST_NONE;
                return false;
            }
        }
        if (request == VOICE_REQUEST_BACK || request == VOICE_REQUEST_LATER) {
            system_ui_voice_delete_locked(p->owner);
            return false;
        }
        p->request = VOICE_REQUEST_NONE;
        // Keep reading the same generation, including replies and task results
        // published after the microphone closes.
        p->frame.phase = p->generation ? SYSTEM_UI_VOICE_STOPPING : SYSTEM_UI_VOICE_ENDED;
        if (!p->generation) {
            present(p, false);
        }
    }
    return p->generation != 0;
}

static void refresh(lv_timer_t *timer)
{
    system_ui_voice_panel_handle_t p = lv_timer_get_user_data(timer);
    system_ui_voice_t *voice = p->owner;
    const system_ui_voice_config_t *ops = &voice->ops;
    if (p->notice) {
        if (p->request == VOICE_REQUEST_BACK || lv_tick_elaps(p->notice_since) >= VOICE_NOTICE_MS) {
            system_ui_voice_delete_locked(voice);
        }
        return;
    }
    if (!handle_request(p, ops)) {
        return;
    }
    // Consume a few pending revisions before LVGL redraws. Bound both the
    // count and elapsed time so touch can still run during history replay.
    uint32_t start = lv_tick_get();
    for (unsigned i = 0; i < VOICE_READ_BURST; ++i) {
        esp_err_t err = ops->read(ops->user_ctx, p->generation, &p->frame);
        if (err == ESP_ERR_NOT_FINISHED) {
            return;
        }
        if (err == ESP_ERR_INVALID_STATE) {
            // Disabled or superseded. Never expose the replacement's subtitles or end it.
            system_ui_voice_delete_locked(voice);
            return;
        }
        if (err != ESP_OK || (unsigned)p->frame.phase > SYSTEM_UI_VOICE_FAILED) {
            show_notice(p, err != ESP_OK ? err : ESP_ERR_INVALID_STATE);
            return;
        }
        present(p, false);
        if (!p->frame.more || lv_tick_elaps(start) >= VOICE_CATCH_UP_MS) {
            break;
        }
    }
    bool review = p->frame.phase >= SYSTEM_UI_VOICE_ENDED;
    lv_timer_set_period(timer, p->frame.more ? VOICE_CATCH_UP_MS : review ? VOICE_REVIEW_MS : VOICE_POLL_MS);
}

void system_ui_voice_scene_changed_locked(system_ui_voice_t *voice, bool raw)
{
    if (!voice || !voice->panel) {
        return;
    }
    system_ui_voice_panel_handle_t p = voice->panel;
    if (raw) {
        display_service_set_modal_touch_locked(false);
        // Respect the new owner. Never stop someone else's session on implicit dismissal.
        if (p->owned) {
            lv_obj_add_flag(p->page, LV_OBJ_FLAG_HIDDEN);
            p->request = VOICE_REQUEST_BACK;
            lv_timer_ready(p->timer);
        } else {
            system_ui_voice_delete_locked(voice);
        }
        return;
    }
}

static esp_err_t show_panel(system_ui_voice_t *voice, bool toggle, uint32_t attach)
{
    if (!voice || !voice->active || !voice->ops.open || display_service_has_exclusive_raw_session_locked()) {
        return ESP_ERR_INVALID_STATE;
    }
    system_ui_voice_panel_handle_t p = voice->panel;
    if (p && attach) {
        // Duplicate or delayed events must not toggle a live session, replace
        // a newer view, or undo an explicit dismissal.
        if ((p->generation && (int32_t)(attach - p->generation) <= 0) ||
                p->request == VOICE_REQUEST_BACK || p->request == VOICE_REQUEST_END || p->request == VOICE_REQUEST_LATER) {
            return ESP_OK;
        }
        system_ui_voice_delete_locked(voice);
        p = NULL;
    }
    if (p) {
        if (toggle && p->request != VOICE_REQUEST_BACK && p->frame.phase != SYSTEM_UI_VOICE_STOPPING) {
            p->request = p->notice ? VOICE_REQUEST_BACK :
                         p->frame.phase == SYSTEM_UI_VOICE_PAIRING ? VOICE_REQUEST_LATER :
                         p->frame.phase >= SYSTEM_UI_VOICE_ENDED ? VOICE_REQUEST_START : VOICE_REQUEST_END;
            lv_timer_set_period(p->timer, VOICE_POLL_MS);
            lv_timer_ready(p->timer);
        }
        return ESP_OK;
    }
    p = calloc(1, sizeof(*p));
    if (!p) {
        return ESP_ERR_NO_MEM;
    }
    p->owner = voice;
    p->palette = voice_palette_from_theme(voice->env.theme);
    p->bottom_mode = system_ui_voice_shortcut_metrics(voice).bottom;
    // refresh() reads only this generation and dismisses a superseded view.
    // An attached session is shared. Back never stops it.
    p->generation = attach;
    p->request = attach ? VOICE_REQUEST_NONE : VOICE_REQUEST_START;
    voice->panel = p;
    if (voice->env.on_visibility_change) {
        voice->env.on_visibility_change(voice->env.host_ctx);
    }
    if (!create_page(p) || !(p->timer = lv_timer_create(refresh, VOICE_POLL_MS, p))) {
        system_ui_voice_delete_locked(voice);
        return ESP_ERR_NO_MEM;
    }
    display_service_set_modal_touch_locked(true);
    lv_timer_ready(p->timer);
    return ESP_OK;
}

esp_err_t system_ui_voice_show_locked(system_ui_voice_t *voice, bool toggle)
{
    return show_panel(voice, toggle, 0);
}

esp_err_t system_ui_voice_attach_locked(system_ui_voice_t *voice, uint32_t generation)
{
    return generation ? show_panel(voice, false, generation) : ESP_ERR_INVALID_ARG;
}
