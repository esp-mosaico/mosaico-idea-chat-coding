/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "system_ui_private.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lobster_playback.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#define HOME_LOBSTER_FRAME_MS 50
#define HOME_LOBSTER_IDLE_MS 100
#define HOME_LOBSTER_STATUS_MS 500
#define HOME_VOICE_STATUS_MS 150
#define HOME_LOBSTER_MAX_FRAME_MS 250
#define HOME_LOBSTER_IDLE_BUDGET_PCT 20
#define HOME_LOBSTER_ACTIVE_BUDGET_PCT 40
#define HOME_LOBSTER_US_PER_MS INT64_C(1000)
#define HOME_LOBSTER_SCALE_PAD 2
#define HOME_LOBSTER_MIN_PANEL_SIDE 240
#define HOME_LOBSTER_ZOOM 2
#define HOME_LOBSTER_MAX_SCALE (LV_SCALE_NONE * HOME_LOBSTER_ZOOM)
#define HOME_LOBSTER_BORDER 1
#define HOME_LOBSTER_CAPTION_INSET_PCT 12
#define HOME_LOBSTER_CAPTION_MAX_WIDTH 400
#define HOME_LOBSTER_CAPTION_CAPACITY 48
#define HOME_LOBSTER_SAMPLE_US INT64_C(5000000)
#define HOME_LOBSTER_NETWORK_MAX_QR_SIDE 192
#define HOME_LOBSTER_NETWORK_TEXT_LINES 3
#define HOME_LOBSTER_SETUP_GAP 1
#define HOME_LOBSTER_WIFI_QR_CAPACITY (sizeof("WIFI:T:nopass;S:;P:;;") + \
                                       2 * (SYSTEM_UI_WIFI_SSID_CAPACITY + SYSTEM_UI_WIFI_PASSWORD_CAPACITY - 2))

struct system_ui_home_lobster_t {
    lobster_scene_t *scene;
    uint16_t *pixels;
    lv_image_dsc_t source;
    lv_obj_t *image;
    lv_obj_t *caption;
    lv_obj_t *content;
    lv_obj_t *network_qr;
    lv_obj_t *network_hint;
    lv_obj_t *network_name;
    lv_obj_t *network_address;
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    lv_obj_t *dot;
    lv_obj_t *network_note;
    lv_font_t *network_font;
    uint32_t voice_poll_tick;
#endif
    int32_t network_qr_space;
    int32_t network_row_gap;
    char wifi_qr_payload[HOME_LOBSTER_WIFI_QR_CAPACITY];
    lv_timer_t *timer;
    lobster_playback_t playback;
    size_t caption_subagents;
    // Updated only under the LVGL lock, from the timer and display refresh callbacks.
    lv_display_t *display;
    int64_t frame_start_us, render_us, refresh_start_us, next_frame_us;
    bool frame_pending;
#if CONFIG_APP_AGENT_EVENT_LOG
    int64_t sample_start_us;
    uint32_t presented_frames;
    bool sample_reported;
#endif
};

static char *append_wifi_qr_field(char *dest, const char *value)
{
    while (*value) {
        if (strchr("\\;,\":", *value)) {
            *dest++ = '\\';
        }
        *dest++ = *value++;
    }
    *dest++ = ';';
    return dest;
}

static lv_result_t update_ap_qr(system_ui_home_lobster_handle_t view, const system_ui_network_snapshot_t *network)
{
    char *payload = view->wifi_qr_payload;
    bool secured = network->ap_password[0] != '\0';
    char *end = payload + snprintf(payload, sizeof(view->wifi_qr_payload), "WIFI:T:%s;S:", secured ? "WPA" : "nopass");
    end = append_wifi_qr_field(end, network->ap_ssid);
    if (secured) {
        memcpy(end, "P:", sizeof("P:") - 1);
        end = append_wifi_qr_field(end + sizeof("P:") - 1, network->ap_password);
    }
    *end++ = ';';
    lv_result_t result = lv_qrcode_update(view->network_qr, payload, end - payload);
    memset(payload, 0, sizeof(view->wifi_qr_payload));
    return result;
}

static bool has_ipv4_address(const char *ip)
{
    return ip[0] && strcmp(ip, "0.0.0.0") != 0;
}

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
static void fit_network_row(system_ui_home_lobster_handle_t view, bool station)
{
    lv_obj_t *row = lv_obj_get_parent(view->network_name);
    lv_obj_set_flex_flow(row, station ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
    if (!station) {
        lv_obj_set_width(view->network_name, lv_pct(100));
        lv_obj_set_width(view->network_address, lv_pct(100));
        return;
    }
    const lv_font_t *font = lv_obj_get_style_text_font(view->network_address, 0);
    lv_point_t name, address;
    lv_text_get_size(&name, lv_label_get_text(view->network_name), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&address, lv_label_get_text(view->network_address), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    // Only the SSID scrolls. Keep the complete address still and readable.
    int32_t available = CHRISTMAS_NETWORK_WIDTH - 2 * CHRISTMAS_NETWORK_PAD - address.x;
    lv_obj_set_width(view->network_name, system_ui_clamp_i32(name.x, 1, system_ui_max_i32(1, available)));
    lv_obj_set_width(view->network_address, address.x);
}
#endif

static void set_network_view(system_ui_home_lobster_handle_t view, bool network)
{
    const lv_font_t *font = s_ui.font ? s_ui.font : lv_font_get_default();
    if (network && s_ui.launcher_font) {
        font = s_ui.launcher_font;
    }
    lv_obj_set_style_text_font(s_ui.status_label, font, 0);
    lv_obj_set_flag(view->image, LV_OBJ_FLAG_HIDDEN, network);
    lv_obj_set_flag(view->caption, LV_OBJ_FLAG_HIDDEN, network && !system_ui_wish_mode());
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (system_ui_christmas_full()) {
        int32_t line = lv_font_get_line_height(font);
        lv_obj_set_style_text_font(view->caption, font, 0);
        lv_obj_set_height(view->caption, line);
        lv_obj_set_y(view->caption, CHRISTMAS_STATUS_Y - line / 2);
        lv_obj_set_flag(s_ui.time_label, LV_OBJ_FLAG_HIDDEN, network);
        if (s_ui.date_label) {
            lv_obj_set_flag(s_ui.date_label, LV_OBJ_FLAG_HIDDEN, network);
        }
        int32_t top = network ? CHRISTMAS_NETWORK_TOP : CHRISTMAS_IMAGE_TOP;
        lv_obj_set_y(view->content, top);
        lv_obj_set_height(view->content, (int32_t)s_ui.height - CHRISTMAS_CONTENT_INSET - top);
    } else
#endif
    {
        lv_obj_set_height(s_ui.status_label, network ? LV_SIZE_CONTENT : lv_pct(100));
    }
    system_ui_home_update_locked();
    lv_obj_invalidate(view->content);
    system_ui_home_lobster_sync_locked();
}

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
static void position_status(system_ui_home_lobster_handle_t view, int32_t line_height)
{
    lv_obj_align(view->caption, LV_ALIGN_TOP_LEFT, CHRISTMAS_MARGIN, CHRISTMAS_STATUS_Y - line_height / 2);
    lv_obj_set_width(view->caption, (int32_t)s_ui.width / 2);
    lv_label_set_long_mode(view->caption, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(view->caption, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(view->caption, system_ui_color(SYSTEM_UI_COLOR_TEXT), 0);
    view->dot = lv_obj_create(view->caption);
    if (!view->dot) {
        return;
    }
    lv_obj_set_style_pad_left(view->caption, CHRISTMAS_DOT_INSET, 0);
    lv_obj_remove_style_all(view->dot);
    lv_obj_remove_flag(view->dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(view->dot, CHRISTMAS_DOT_SIZE, CHRISTMAS_DOT_SIZE);
    lv_obj_set_style_bg_opa(view->dot, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(view->dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(view->dot, system_ui_color(CHRISTMAS_GOLD), 0);
    lv_obj_align(view->dot, LV_ALIGN_LEFT_MID, -CHRISTMAS_DOT_INSET, 0);
}
#endif

static void layout_network_page(system_ui_home_lobster_handle_t view, bool station, const char *hint)
{
    int32_t side = view->network_qr_space;
    int32_t limit = HOME_LOBSTER_NETWORK_MAX_QR_SIDE;
    if (!station) {
        // The browser address and Basic Settings instruction occupy separate lines.
        side -= lv_font_get_line_height(lv_obj_get_style_text_font(view->network_address, 0));
    }
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (system_ui_wish_mode()) {
        limit = CHRISTMAS_QR_SIDE;
    } else
#endif
    {
        // Show the hotspot below the instruction, but the current Wi-Fi before the console link.
        bool name_first = lv_obj_get_index(view->network_name) < lv_obj_get_index(view->network_hint);
        if (name_first != station) {
            lv_obj_swap(view->network_name, view->network_hint);
        }
        int32_t gap = station ? view->network_row_gap : HOME_LOBSTER_SETUP_GAP;
        lv_obj_set_style_pad_row(view->content, gap, 0);
        side -= HOME_LOBSTER_NETWORK_TEXT_LINES * gap;
        if (strchr(hint, '\n')) {
            side -= lv_font_get_line_height(lv_obj_get_style_text_font(view->network_hint, 0));
        }
    }
    side = system_ui_clamp_i32(side, 1, limit);
    lv_draw_buf_t *buf = lv_canvas_get_draw_buf(view->network_qr);
    if (!buf || buf->header.w != side) {
        lv_qrcode_set_size(view->network_qr, side);
    }
}

static void update_network_page(system_ui_home_lobster_handle_t view)
{
    const system_ui_network_snapshot_t *network = &s_ui.network;
    bool full = system_ui_wish_mode();
    lv_result_t result = LV_RESULT_INVALID;
    bool station = network->sta_connected && has_ipv4_address(network->sta_ip);
    const char *hint = station
                       ? system_ui_caption("用手机相机扫码打开控制台", full ? "Scan to open the web console" : "Scan for the console")
                       : system_ui_caption(full ? "手机扫码或在手动扫描并连接下方热点" : "手机扫码或在手动扫描\n并连接下方热点",
                                           full ? "Scan or manually join this hotspot" : "Scan or join manually");
    layout_network_page(view, station, hint);
    if (station) {
        char url[sizeof("http:///") + SYSTEM_UI_IPV4_CAPACITY - 1];
        snprintf(url, sizeof(url), "http://%s/", network->sta_ip);
        result = lv_qrcode_update(view->network_qr, url, strlen(url));
        const char *name = network->sta_ssid[0] ? network->sta_ssid : system_ui_caption("同一 Wi-Fi", "the same Wi-Fi");
        lv_label_set_text_fmt(view->network_name, "%s%s", full ? "" : system_ui_caption("先连 ", "Join "), name);
        lv_label_set_text_fmt(view->network_address, "%s%s", full ? "  ·  " : "", url);
    } else if (network->ap_ssid[0] && has_ipv4_address(network->ap_ip)) {
        if (network->ap_credentials_available) {
            result = update_ap_qr(view, network);
        }
        const char *prefix = result == LV_RESULT_OK ? "" : system_ui_caption("热点 ", "Hotspot: ");
        lv_label_set_text_fmt(view->network_name, "%s%s", prefix, network->ap_ssid);
        lv_label_set_text_fmt(view->network_address,
                              system_ui_caption("浏览器输入 http://%s\n并进入基本设置进行配网",
                                                "Open http://%s\nSet Wi-Fi in Basic Settings"), network->ap_ip);
    } else {
        lv_label_set_text(view->network_name, system_ui_caption("等待网络就绪…", "Waiting for network…"));
        lv_label_set_text(view->network_address, "");
    }

    lv_obj_set_flag(view->network_qr, LV_OBJ_FLAG_HIDDEN, result != LV_RESULT_OK);
    lv_obj_set_flag(view->network_hint, LV_OBJ_FLAG_HIDDEN, result != LV_RESULT_OK);
    lv_label_set_text(view->network_hint, hint);
    lv_obj_set_flag(view->network_address, LV_OBJ_FLAG_HIDDEN, !lv_label_get_text(view->network_address)[0]);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (full) {
        lv_obj_set_flag(view->network_note, LV_OBJ_FLAG_HIDDEN, !station || result != LV_RESULT_OK);
        lv_label_set_text(view->network_note, system_ui_caption("请先让手机连接同一 Wi-Fi", "Join the same Wi-Fi on your phone first"));
        fit_network_row(view, station);
    }
#endif
}

static void clear_network_page(system_ui_home_lobster_handle_t view)
{
    lv_obj_clean(view->content);
    view->network_qr = NULL;
    view->network_hint = NULL;
    view->network_name = NULL;
    view->network_address = NULL;
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    view->network_note = NULL;
#if LV_USE_TINY_TTF
    if (view->network_font) {
        lv_tiny_ttf_destroy(view->network_font);
        view->network_font = NULL;
    }
#endif
#endif
}

static void show_lobster(system_ui_home_lobster_handle_t view)
{
    clear_network_page(view);
    set_network_view(view, false);
}

static lv_obj_t *create_network_label(lv_obj_t *parent, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label) {
        lv_obj_set_width(label, lv_pct(100));
        lv_label_set_long_mode(label, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_line_space(label, 0, 0);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(label, color, 0);
        lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        system_ui_apply_launcher_font(label);
    }
    return label;
}

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
static lv_obj_t *network_group(lv_obj_t *parent, int32_t width, lv_flex_flow_t flow)
{
    lv_obj_t *group = lv_obj_create(parent);
    if (group) {
        lv_obj_remove_style_all(group);
        lv_obj_remove_flag(group, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(group, width, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(group, flow);
        lv_obj_set_flex_align(group, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
    return group;
}

static bool create_network_info(system_ui_home_lobster_handle_t view)
{
    // Keep the instructions clear of the village in the wallpaper.
    lv_obj_t *info = network_group(view->content, CHRISTMAS_NETWORK_WIDTH, LV_FLEX_FLOW_COLUMN);
    if (!info) {
        return false;
    }
    lv_obj_set_style_bg_color(info, system_ui_color(SYSTEM_UI_COLOR_SURFACE), 0);
    lv_obj_set_style_bg_opa(info, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(info, CHRISTMAS_NETWORK_RADIUS, 0);
    lv_obj_set_style_pad_all(info, CHRISTMAS_NETWORK_PAD, 0);
    lv_obj_set_style_pad_row(info, CHRISTMAS_NETWORK_GAP, 0);
    view->network_hint = create_network_label(info, system_ui_color(SYSTEM_UI_COLOR_TEXT));
    view->network_note = create_network_label(info, system_ui_color(SYSTEM_UI_COLOR_MUTED));
    lv_obj_t *row = network_group(info, lv_pct(100), LV_FLEX_FLOW_ROW);
    if (!view->network_hint || !view->network_note || !row) {
        return false;
    }
    view->network_name = create_network_label(row, system_ui_color(CHRISTMAS_MINT));
    view->network_address = create_network_label(row, system_ui_color(SYSTEM_UI_COLOR_MUTED));
    if (!view->network_name || !view->network_address) {
        return false;
    }
#if LV_USE_TINY_TTF
    if (s_ui.font_data) {
        view->network_font = lv_tiny_ttf_create_data_ex(s_ui.font_data, s_ui.font_data_size, CHRISTMAS_NETWORK_FONT_SIZE,
                                                        LV_FONT_KERNING_NORMAL, CHRISTMAS_NETWORK_FONT_CACHE);
        if (view->network_font) {
            lv_obj_set_style_text_font(view->network_note, view->network_font, 0);
            lv_obj_set_style_text_font(view->network_name, view->network_font, 0);
            lv_obj_set_style_text_font(view->network_address, view->network_font, 0);
        }
    }
#endif
    int32_t title_height = lv_font_get_line_height(lv_obj_get_style_text_font(view->network_hint, 0));
    int32_t detail_height = lv_font_get_line_height(lv_obj_get_style_text_font(view->network_note, 0));
    int32_t info_height = title_height + 2 * (detail_height + CHRISTMAS_NETWORK_GAP + CHRISTMAS_NETWORK_PAD);
    int32_t available = (int32_t)s_ui.height - CHRISTMAS_CONTENT_INSET - CHRISTMAS_NETWORK_TOP;
    view->network_qr_space = available - CHRISTMAS_QR_GAP - info_height;
    return true;
}
#endif

bool system_ui_home_lobster_network_visible_locked(void)
{
    return s_ui.home_lobster && s_ui.home_lobster->network_qr;
}

void system_ui_home_lobster_show_network_locked(void)
{
    system_ui_home_lobster_handle_t view = s_ui.home_lobster;
    if (!view || view->network_qr) {
        return;
    }

    view->network_qr = lv_qrcode_create(view->content);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (system_ui_christmas_full()) {
        if (!create_network_info(view)) {
            show_lobster(view);
            return;
        }
    } else
#endif
    {
        view->network_name = create_network_label(view->content, system_ui_color(SYSTEM_UI_COLOR_MUTED));
        view->network_hint = create_network_label(view->content, system_ui_color(SYSTEM_UI_COLOR_TEXT));
        view->network_address = create_network_label(view->content, system_ui_color(SYSTEM_UI_COLOR_MUTED));
    }
    if (!view->network_qr || !view->network_hint || !view->network_name || !view->network_address || view->network_qr_space <= 0) {
        show_lobster(view);
        return;
    }
    lv_qrcode_set_dark_color(view->network_qr, lv_color_black());
    lv_qrcode_set_light_color(view->network_qr, lv_color_white());
    lv_qrcode_set_quiet_zone(view->network_qr, true);
    lv_obj_remove_flag(view->network_qr, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    set_network_view(view, true);
}

static void toggle_home_content(lv_event_t *event)
{
    system_ui_home_lobster_handle_t view = lv_event_get_user_data(event);
    if (display_service_has_exclusive_session() ||
            lv_tileview_get_tile_active(s_ui.tileview) != s_ui.home_tile) {
        return;
    }
    if (view->network_qr) {
        show_lobster(view);
        return;
    }

    system_ui_home_lobster_show_network_locked();
}

static const char *activity_caption(lobster_caption_t state)
{
    bool wish = system_ui_wish_mode();
    switch (state) {
    case LOBSTER_CAPTION_IDLE:
        if (wish && !s_ui.network.sta_connected) {
            return system_ui_caption("等待联网", "Waiting for Wi-Fi");
        }
        return wish ? system_ui_caption("小虾就位", "Claw is ready") : system_ui_caption("空闲中", "Agent idle");
    case LOBSTER_CAPTION_WORKING:
        return wish ? system_ui_caption("努力中…", "Working on it") : system_ui_caption("处理中", "Agent working");
    case LOBSTER_CAPTION_WAITING:
        return wish ? system_ui_caption("等你确认", "Your call") : system_ui_caption("等待确认", "Approval needed");
    case LOBSTER_CAPTION_SUCCEEDED:
        return wish ? system_ui_caption("搞定啦！", "All done!") : system_ui_caption("已完成", "Agent finished");
    case LOBSTER_CAPTION_FAILED:
        return wish ? system_ui_caption("没搞定…", "Couldn't do it") : system_ui_caption("执行失败", "Agent failed");
    case LOBSTER_CAPTION_CANCELLED:
        return system_ui_caption("已取消", "Agent cancelled");
    case LOBSTER_CAPTION_INTERRUPTED:
        return wish ? system_ui_caption("被打断啦", "Interrupted") : system_ui_caption("已中断", "Agent interrupted");
    default:
        return wish ? system_ui_caption("准备中…", "Getting ready…") : system_ui_caption("准备中", "Agent not ready");
    }
}

static void set_caption(system_ui_home_lobster_handle_t view, lobster_caption_t caption, size_t active_subagents)
{
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (view->dot) {
        uint32_t color = CHRISTMAS_GOLD;
        if (caption == LOBSTER_CAPTION_FAILED) {
            color = CHRISTMAS_ALERT;
        } else if ((caption == LOBSTER_CAPTION_IDLE && s_ui.network.sta_connected) || caption == LOBSTER_CAPTION_SUCCEEDED) {
            color = CHRISTMAS_MINT;
        }
        lv_obj_set_style_bg_color(view->dot, system_ui_color(color), 0);
    }
#endif
    if (caption == LOBSTER_CAPTION_WORKING && active_subagents > 0) {
        char text[HOME_LOBSTER_CAPTION_CAPACITY];
        if (system_ui_use_chinese()) {
            snprintf(text, sizeof(text), "处理中（%u 个子任务）", (unsigned)active_subagents);
        } else {
            snprintf(text, sizeof(text), "Working (%u %s)", (unsigned)active_subagents,
                     active_subagents == 1 ? "subagent" : "subagents");
        }
        lv_label_set_text(view->caption, text);
        return;
    }
    lv_label_set_text(view->caption, activity_caption(caption));
}

void system_ui_home_lobster_refresh_locked(void)
{
    system_ui_home_lobster_handle_t view = s_ui.home_lobster;
    if (view) {
        set_caption(view, view->playback.caption, view->caption_subagents);
        if (view->network_qr) {
            update_network_page(view);
        }
    }
}

#if CONFIG_APP_AGENT_EVENT_LOG
static const char *const poses[] = {"IDLE", "HELLO", "WORK", "HAPPY"};
#endif

static void frame_presented(lv_event_t *event)
{
    system_ui_home_lobster_handle_t view = lv_event_get_user_data(event);
    if (!view->frame_pending) {
        return;
    }
    int64_t now_us = esp_timer_get_time();
    if (lv_event_get_code(event) == LV_EVENT_REFR_START) {
        view->refresh_start_us = now_us;
        return;
    }
    view->frame_pending = false;
    // Count rasterization and the LVGL refresh, excluding the wait between them.
    // Slow panels get additional time between frames. Never catch up in a burst.
    int64_t cost_us = view->render_us + (now_us - view->refresh_start_us);
    bool idle = view->playback.pose == LOBSTER_IDLE;
    int budget = idle ? HOME_LOBSTER_IDLE_BUDGET_PCT : HOME_LOBSTER_ACTIVE_BUDGET_PCT;
    int64_t period_us = cost_us * 100 / budget;
    int64_t min_us = (idle ? HOME_LOBSTER_IDLE_MS : HOME_LOBSTER_FRAME_MS) * HOME_LOBSTER_US_PER_MS;
    int64_t max_us = HOME_LOBSTER_MAX_FRAME_MS * HOME_LOBSTER_US_PER_MS;
    view->next_frame_us = view->frame_start_us + LV_CLAMP(min_us, period_us, max_us);
#if CONFIG_APP_AGENT_EVENT_LOG
    if (view->sample_reported) {
        return;
    }
    if (!view->sample_start_us) {
        view->sample_start_us = now_us;
        return;
    }
    ++view->presented_frames;
    int64_t elapsed = now_us - view->sample_start_us;
    if (elapsed >= HOME_LOBSTER_SAMPLE_US) {
        uint32_t fps_x10 = (uint32_t)(view->presented_frames * INT64_C(10000000) / elapsed);
        ESP_LOGI(SYSTEM_UI_TAG, "Home lobster presented %" PRIu32 ".%" PRIu32 " fps, RGB565 buffer=%" PRIu32 " bytes",
                 fps_x10 / 10, fps_x10 % 10, view->source.data_size);
        view->sample_reported = true;
    }
#endif
}

static void pause_playback(system_ui_home_lobster_handle_t view)
{
    lv_timer_pause(view->timer);
    view->playback.visible = false;
    view->next_frame_us = 0;
    view->frame_pending = false;
#if CONFIG_APP_AGENT_EVENT_LOG
    view->sample_start_us = 0;
    view->presented_frames = 0;
    view->sample_reported = false;
#endif
}

static bool home_visible(void)
{
    return s_ui.started && !s_ui.voice_panel && !display_service_has_exclusive_session() &&
           lv_screen_active() == s_ui.home_screen && lv_tileview_get_tile_active(s_ui.tileview) == s_ui.home_tile;
}

void system_ui_home_lobster_sync_locked(void)
{
    system_ui_home_lobster_handle_t view = s_ui.home_lobster;
    if (!view) {
        return;
    }
    pause_playback(view);
    if (!home_visible() || (view->network_qr && lv_obj_has_flag(view->caption, LV_OBJ_FLAG_HIDDEN))) {
        return;
    }
    // On large screens the network page still shows the Agent status.
    lv_timer_set_period(view->timer, view->network_qr ? HOME_LOBSTER_STATUS_MS : HOME_LOBSTER_FRAME_MS);
    lv_timer_resume(view->timer);
    lv_timer_ready(view->timer);
}

static void home_visibility_changed(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (lv_event_get_target(event) != lv_event_get_current_target(event)) {
        return;
    }
    if (code == LV_EVENT_SCREEN_UNLOAD_START || code == LV_EVENT_SCROLL_BEGIN) {
        pause_playback(lv_event_get_user_data(event));
    } else {
        system_ui_home_lobster_sync_locked();
    }
}

static bool render_pose(system_ui_home_lobster_handle_t view, lobster_pose_t pose, float seconds)
{
    if (!lobster_scene_render(view->scene, view->pixels, LOBSTER_SURFACE_PIXELS, pose, seconds)) {
        return false;
    }
    // The fixed wallpaper must show through the sky around the character.
    // RGB565A8 stores a separate alpha plane after the color pixels.
    uint8_t *alpha = NULL;
    uint16_t sky = lv_color_to_u16(system_ui_color(SYSTEM_UI_COLOR_BG));
    if (view->source.header.cf == LV_COLOR_FORMAT_RGB565A8) {
        alpha = (uint8_t *)(view->pixels + view->source.header.w * view->source.header.h);
    }
    if (view->source.header.w == LOBSTER_SURFACE_WIDTH) {
        if (alpha) {
            for (size_t i = 0; i < LOBSTER_SURFACE_PIXELS; ++i) {
                alpha[i] = view->pixels[i] == sky ? LV_OPA_TRANSP : LV_OPA_COVER;
            }
        }
        return true;
    }
    // Expand backwards so LVGL can draw unscaled scanlines.
    const int width = LOBSTER_SURFACE_WIDTH * HOME_LOBSTER_ZOOM;
    for (int y = LOBSTER_SURFACE_HEIGHT - 1; y >= 0; --y) {
        uint16_t *src = view->pixels + y * LOBSTER_SURFACE_WIDTH;
        uint16_t *dst = view->pixels + y * HOME_LOBSTER_ZOOM * width;
        uint8_t *mask = alpha ? alpha + y * HOME_LOBSTER_ZOOM * width : NULL;
        for (int x = LOBSTER_SURFACE_WIDTH - 1; x >= 0; --x) {
            uint16_t pixel = src[x];
            dst[2 * x] = pixel;
            dst[2 * x + 1] = pixel;
            if (mask) {
                mask[2 * x] = mask[2 * x + 1] = pixel == sky ? LV_OPA_TRANSP : LV_OPA_COVER;
            }
        }
        memcpy(dst + width, dst, width * sizeof(*dst));
        if (mask) {
            memcpy(mask + width, mask, width);
        }
    }
    return true;
}

static bool invalidate_motion(system_ui_home_lobster_handle_t view, const lobster_footprint_t *previous, int32_t dx)
{
    const lobster_footprint_t *current = lobster_scene_footprint(view->scene);
    lv_area_t origin;
    lv_obj_get_coords(view->image, &origin);
    lv_point_t pivot = {0, 0};
    int32_t scale = HOME_LOBSTER_MAX_SCALE;
    if (view->source.header.w == LOBSTER_SURFACE_WIDTH) {
        lv_image_get_pivot(view->image, &pivot);
        scale = lv_image_get_scale(view->image);
    }
    bool pending = false;
    for (int i = 0; i < LOBSTER_BAND_COUNT; ++i) {
        lobster_bounds_t a = previous->bands[i], b = current->bands[i];
        if (!a.right && !b.right) {
            continue;
        }
        if (!a.right) {
            a = b;
        } else if (!b.right) {
            b = a;
        }
        // Invalidate the old silhouette as well as the new one. The image scales
        // about its pivot, so round outward in display pixels at both edges.
        lv_point_t lo = {LV_MIN(a.left, b.left), LV_MIN(a.top, b.top)};
        lv_point_t hi = {LV_MAX(a.right, b.right), LV_MAX(a.bottom, b.bottom)};
        lv_point_transform(&lo, 0, scale, scale, &pivot, true);
        lv_point_transform(&hi, 0, scale, scale, &pivot, true);
        lv_area_t area = {
            .x1 = origin.x1 + lo.x - HOME_LOBSTER_SCALE_PAD,
            .y1 = origin.y1 + lo.y - HOME_LOBSTER_SCALE_PAD,
            .x2 = origin.x1 + hi.x - 1 + HOME_LOBSTER_SCALE_PAD,
            .y2 = origin.y1 + hi.y - 1 + HOME_LOBSTER_SCALE_PAD,
        };
        // Scroll damage extends beyond the current image into the previous position.
        area.x1 += LV_MIN(0, dx);
        area.x2 += LV_MAX(0, dx);
        if (lv_obj_invalidate_area(dx ? s_ui.tileview : view->image, &area) == LV_RESULT_OK) {
            pending = true;
        }
    }
    return pending;
}

bool system_ui_home_lobster_scroll_locked(lv_obj_t *child, int32_t dx)
{
    system_ui_home_lobster_handle_t view = s_ui.home_lobster;
    if (!view || child != view->image || view->source.header.cf != LV_COLOR_FORMAT_RGB565A8) {
        return false;
    }
    // The pose is frozen while scrolling. Its rasterizer already knows the
    // occupied spans, so skip the transparent corners without scanning pixels.
    invalidate_motion(view, lobster_scene_footprint(view->scene), dx);
    return true;
}

static void render_frame(lv_timer_t *timer)
{
    system_ui_home_lobster_handle_t view = lv_timer_get_user_data(timer);
    if (!home_visible()) {
        pause_playback(view);
        return;
    }

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (!view->playback.visible || lv_tick_elaps(view->voice_poll_tick) >= HOME_VOICE_STATUS_MS) {
        view->voice_poll_tick = lv_tick_get();
        system_ui_voice_refresh_shortcut_locked();
    }
#endif
    system_ui_agent_activity_t activity;
    esp_err_t err = s_ui.get_agent_activity(&activity, s_ui.agent_activity_ctx);
    // The snapshot can contain a just-finished turn, so sample the clock after the read.
    int64_t now_us = esp_timer_get_time();
    lobster_pose_t previous_pose = view->playback.pose;
    if (err == ESP_OK) {
        bool entering = !view->playback.visible;
        lobster_caption_t previous_caption = view->playback.caption;
#if CONFIG_APP_AGENT_EVENT_LOG
        int64_t previous_start = view->playback.started_at_us;
#endif
        lobster_playback_update(&view->playback, &activity, now_us, esp_random);
        size_t shown_subagents = (view->playback.caption == LOBSTER_CAPTION_WORKING) ? activity.active_subagents : 0;
        if (entering || previous_caption != view->playback.caption || view->caption_subagents != shown_subagents) {
            set_caption(view, view->playback.caption, shown_subagents);
            view->caption_subagents = shown_subagents;
        }
#if CONFIG_APP_AGENT_EVENT_LOG
        if (entering || previous_pose != view->playback.pose || previous_start != view->playback.started_at_us) {
            ESP_LOGI(SYSTEM_UI_TAG, "Home lobster %s (%s)", poses[view->playback.pose], activity_caption(view->playback.caption));
        }
#endif
    }
    if (view->network_qr || !view->playback.visible || view->playback.caption == LOBSTER_CAPTION_NOT_READY ||
            ((view->frame_pending || previous_pose == view->playback.pose) && now_us < view->next_frame_us)) {
        return;
    }

    lobster_footprint_t previous = *lobster_scene_footprint(view->scene);
    float seconds = (float)(now_us - view->playback.started_at_us) / 1000000.0f;
    if (render_pose(view, view->playback.pose, seconds)) {
        view->frame_start_us = now_us;
        view->render_us = esp_timer_get_time() - now_us;
        // Bound the wait even if the display suppresses an invalidation.
        view->next_frame_us = now_us + HOME_LOBSTER_MAX_FRAME_MS * HOME_LOBSTER_US_PER_MS;
        view->frame_pending = invalidate_motion(view, &previous, 0);
    }
}

void system_ui_home_lobster_delete_locked(void)
{
    system_ui_home_lobster_handle_t view = s_ui.home_lobster;
    if (!view) {
        return;
    }
    s_ui.home_lobster = NULL;
    if (view->timer) {
        lv_timer_delete(view->timer);
    }
    if (view->display) {
        lv_display_remove_event_cb_with_user_data(view->display, frame_presented, view);
        lv_obj_remove_event_cb_with_user_data(s_ui.home_screen, home_visibility_changed, view);
        lv_obj_remove_event_cb_with_user_data(s_ui.tileview, home_visibility_changed, view);
    }
    if (view->caption) {
        lv_obj_delete(view->caption);
    }
    if (view->content) {
        clear_network_page(view);
        lv_obj_delete(view->content);
    }
    if (view->image) {
        lv_obj_delete(view->image);
        lv_image_cache_drop(&view->source);
    }
    free(view->pixels);
    lobster_scene_destroy(view->scene);
    free(view);
}

esp_err_t system_ui_home_lobster_create_locked(int32_t top, int32_t pad)
{
    int32_t short_side = system_ui_short_side_from(s_ui.width, s_ui.height);
    if (!s_ui.get_agent_activity || short_side < HOME_LOBSTER_MIN_PANEL_SIDE) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    const lv_font_t *font = s_ui.font ? s_ui.font : lv_font_get_default();
    int32_t line_height = lv_font_get_line_height(font);
    int32_t caption_y = (int32_t)s_ui.height -
                        system_ui_max_i32(line_height + pad / 2,
                                          (int32_t)s_ui.height * HOME_LOBSTER_CAPTION_INSET_PCT / 100);
    int32_t bottom = caption_y - system_ui_clamp_i32(short_side / 30, 4, 16);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (system_ui_christmas_full()) {
        top = CHRISTMAS_IMAGE_TOP;
        bottom = (int32_t)s_ui.height - CHRISTMAS_FOOTER;
    }
#endif
    int32_t available_width = (int32_t)s_ui.width - pad * 2;
    int32_t available_height = bottom - top;
    int32_t scale = system_ui_min_i32(available_width * LV_SCALE_NONE / LOBSTER_SURFACE_WIDTH,
                                      available_height * LV_SCALE_NONE / LOBSTER_SURFACE_HEIGHT);
    if (scale < LV_SCALE_NONE / 2) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    system_ui_home_lobster_handle_t view = calloc(1, sizeof(*view));
    if (!view) {
        return ESP_ERR_NO_MEM;
    }
    s_ui.home_lobster = view;
    view->scene = lobster_scene_create();
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    int zoom = 1;
    bool transparent = system_ui_wish_mode();
    size_t bytes = LOBSTER_SURFACE_PIXELS * (sizeof(*view->pixels) + (transparent ? sizeof(lv_opa_t) : 0));
    // The outer row on each side is always background, including during jumps.
    if (available_width >= HOME_LOBSTER_ZOOM * LOBSTER_SURFACE_WIDTH &&
            available_height >= HOME_LOBSTER_ZOOM * (LOBSTER_SURFACE_HEIGHT - 2 * HOME_LOBSTER_BORDER)) {
        view->pixels = heap_caps_malloc(bytes * HOME_LOBSTER_ZOOM * HOME_LOBSTER_ZOOM, caps);
        if (view->pixels) {
            zoom = HOME_LOBSTER_ZOOM;
            scale = LV_SCALE_NONE;
        }
    }
    if (!view->pixels) {
        view->pixels = heap_caps_malloc(bytes, caps);
    }
    if (!view->scene || !view->pixels) {
        goto no_memory;
    }
    view->source = (lv_image_dsc_t) {
        .header = {
            .magic = LV_IMAGE_HEADER_MAGIC,
            .cf = transparent ? LV_COLOR_FORMAT_RGB565A8 : LV_COLOR_FORMAT_RGB565,
            .w = LOBSTER_SURFACE_WIDTH * zoom,
            .h = LOBSTER_SURFACE_HEIGHT * zoom,
            .stride = LOBSTER_SURFACE_WIDTH * zoom * sizeof(*view->pixels),
        },
        .data_size = bytes * zoom * zoom,
        .data = (const uint8_t *)view->pixels,
    };
    if (!render_pose(view, LOBSTER_IDLE, 0)) {
        goto no_memory;
    }
    view->image = lv_image_create(s_ui.home_tile);
    if (!view->image) {
        goto no_memory;
    }
    lv_image_set_src(view->image, &view->source);
    lv_image_set_antialias(view->image, false);
    scale = system_ui_min_i32(scale, HOME_LOBSTER_MAX_SCALE);
    lv_image_set_scale(view->image, scale);
    lv_obj_align(view->image, LV_ALIGN_CENTER, 0, (top + bottom - (int32_t)s_ui.height) / 2);
    lv_obj_remove_flag(view->image, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    view->caption = lv_label_create(s_ui.home_tile);
    if (!view->caption) {
        goto no_memory;
    }
    lv_label_set_text(view->caption, activity_caption(LOBSTER_CAPTION_NOT_READY));
    lv_obj_set_size(view->caption, system_ui_min_i32(available_width, HOME_LOBSTER_CAPTION_MAX_WIDTH), line_height);
    lv_label_set_long_mode(view->caption, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(view->caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(view->caption, system_ui_color(SYSTEM_UI_COLOR_MUTED), 0);
    system_ui_apply_font(view->caption);
    lv_obj_align(view->caption, LV_ALIGN_TOP_MID, 0, caption_y);

    view->content = lv_obj_create(s_ui.home_tile);
    if (!view->content) {
        goto no_memory;
    }
    int32_t content_height = caption_y + line_height - top;
    int32_t row_gap = system_ui_max_i32(pad / 3, 4);
    view->network_row_gap = row_gap;
    const lv_font_t *network_font = s_ui.launcher_font ? s_ui.launcher_font : font;
    int32_t text_height = HOME_LOBSTER_NETWORK_TEXT_LINES * lv_font_get_line_height(network_font);
    view->network_qr_space = content_height - text_height;
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    if (system_ui_christmas_full()) {
        int32_t edge = (int32_t)s_ui.height - CHRISTMAS_CONTENT_INSET;
        content_height = edge - top;
        row_gap = CHRISTMAS_QR_GAP;
        position_status(view, line_height);
    }
#endif
    lv_obj_remove_style_all(view->content);
    lv_obj_add_flag(view->content, SYSTEM_UI_FLAG_HIT_TARGET);
    lv_obj_set_size(view->content, available_width, content_height);
    lv_obj_align(view->content, LV_ALIGN_TOP_MID, 0, top);
    lv_obj_set_flex_flow(view->content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(view->content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(view->content, row_gap, 0);
    lv_obj_remove_flag(view->content, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_add_flag(view->content, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    system_ui_add_click_feedback(view->content);
    if (!lv_obj_add_event_cb(view->content, toggle_home_content, LV_EVENT_SHORT_CLICKED, view)) {
        goto no_memory;
    }

    view->timer = lv_timer_create(render_frame, HOME_LOBSTER_FRAME_MS, view);
    if (!view->timer) {
        goto no_memory;
    }
    lv_timer_pause(view->timer);
    view->display = lv_obj_get_display(s_ui.home_screen);
    lv_display_add_event_cb(view->display, frame_presented, LV_EVENT_REFR_START, view);
    lv_display_add_event_cb(view->display, frame_presented, LV_EVENT_REFR_READY, view);
    if (!lv_obj_add_event_cb(s_ui.home_screen, home_visibility_changed, LV_EVENT_SCREEN_UNLOAD_START, view) ||
            !lv_obj_add_event_cb(s_ui.home_screen, home_visibility_changed, LV_EVENT_SCREEN_LOADED, view) ||
            !lv_obj_add_event_cb(s_ui.tileview, home_visibility_changed, LV_EVENT_SCROLL_BEGIN, view) ||
            !lv_obj_add_event_cb(s_ui.tileview, home_visibility_changed, LV_EVENT_SCROLL_END, view)) {
        goto no_memory;
    }
#if !CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    lv_obj_set_style_bg_color(s_ui.home_screen, lv_color_black(), 0);
#endif
    return ESP_OK;

no_memory:
    system_ui_home_lobster_delete_locked();
    return ESP_ERR_NO_MEM;
}
