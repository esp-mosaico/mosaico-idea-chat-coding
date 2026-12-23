/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "system_ui_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WX_GREEN 0x07c160
#define WX_WARNING 0xffb650
#define WX_ERROR 0xff776c
#define WX_REFRESH_MS 600
#define WX_QR_MAX 260
#define WX_BUTTON_MAX 320

typedef struct system_ui_wechat_panel {
    lv_obj_t *root, *back, *title, *status, *detail, *primary, *network, *qr;
    lv_obj_t *badge;
    lv_timer_t *timer;
    system_ui_wechat_view_t view;
    system_ui_wechat_action_t action;
    bool queued, running, setup;
    int32_t button_h, gap, badge_side;
    char rendered_qr[sizeof(((system_ui_wechat_view_t *)0)->qr)];
} panel_t;

static const char *caption(const char *zh, const char *en)
{
    return system_ui_caption(zh, en);
}

static void text(lv_obj_t *label, const char *value)
{
    if (strcmp(lv_label_get_text(label), value)) {
        lv_label_set_text(label, value);
    }
}

static lv_obj_t *shape(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *obj = lv_obj_create(parent);
    if (obj) {
        lv_obj_remove_style_all(obj);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(obj, w, h);
        lv_obj_set_pos(obj, x, y);
        lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(obj, system_ui_color(color), 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    }
    return obj;
}

esp_err_t system_ui_wechat_icon_locked(lv_obj_t *box, int32_t side)
{
    lv_obj_set_style_bg_color(box, system_ui_color(WX_GREEN), 0);
    lv_obj_set_style_border_width(box, 0, 0);
    // Two overlapping speech bubbles, sized directly in launcher pixels.
    for (int i = 0; i < 2; ++i) {
        int x = side * (i ? 40 : 12) / 100;
        int y = side * (i ? 42 : 19) / 100;
        int w = side * (i ? 49 : 56) / 100;
        int h = w * 4 / 5;
        int eye = side / 16;
        if ((i && !shape(box, x - 2, y - 2, w + 4, h + 4, WX_GREEN)) ||
                !shape(box, x, y, w, h, 0xffffff) ||
                !shape(box, x + (i ? w * 3 / 4 : w / 8), y + h * 3 / 4, w / 7, h / 3, 0xffffff) ||
                !shape(box, x + w / 4, y + h / 3, eye, eye, WX_GREEN) ||
                !shape(box, x + w * 2 / 3, y + h / 3, eye, eye, WX_GREEN)) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

static const char *phase_text(system_ui_wechat_phase_t phase)
{
    switch (phase) {
    case SYSTEM_UI_WX_DISABLED:
        return caption("微信未启用", "WeChat disabled");
    case SYSTEM_UI_WX_UNBOUND:
        return caption("微信未绑定", "Not linked");
    case SYSTEM_UI_WX_CONNECTING:
        return caption("微信连接中…", "Connecting…");
    case SYSTEM_UI_WX_CONNECTED:
        return caption("微信已连接", "Connected");
    case SYSTEM_UI_WX_RETRYING:
        return caption("微信重连中…", "Reconnecting…");
    case SYSTEM_UI_WX_AUTH_FAILED:
        return caption("登录已失效", "Session expired");
    case SYSTEM_UI_WX_STARTING:
        return caption("获取二维码…", "Getting code…");
    case SYSTEM_UI_WX_SCAN:
        return caption("请用微信扫码", "Scan in WeChat");
    case SYSTEM_UI_WX_SCANNED:
        return caption("请在手机上确认", "Confirm on phone");
    case SYSTEM_UI_WX_CONFIRM:
        return caption("确认绑定此账号？", "Link this account?");
    case SYSTEM_UI_WX_SAVING:
        return caption("正在保存…", "Saving…");
    case SYSTEM_UI_WX_BUSY:
        return caption("网页正在配置微信", "Web setup busy");
    case SYSTEM_UI_WX_FAILED:
        return caption("扫码失败或已过期", "Scan failed or expired");
    case SYSTEM_UI_WX_SAVE_FAILED:
        return caption("保存失败，请重试", "Save failed. Retry");
    default:
        return caption("正在启动…", "Starting…");
    }
}

static const char *primary_text(system_ui_wechat_phase_t phase)
{
    switch (phase) {
    case SYSTEM_UI_WX_CONFIRM:
        return caption("确认绑定", "Confirm link");
    case SYSTEM_UI_WX_SCAN:
    case SYSTEM_UI_WX_SCANNED:
        return caption("刷新二维码", "Refresh code");
    case SYSTEM_UI_WX_UNBOUND:
        return caption("绑定微信", "Link WeChat");
    case SYSTEM_UI_WX_FAILED:
    case SYSTEM_UI_WX_SAVE_FAILED:
    case SYSTEM_UI_WX_BUSY:
        return caption("重新扫码", "Try again");
    case SYSTEM_UI_WX_DISABLED:
        return caption("绑定并启用", "Link and enable");
    default:
        return caption("重新绑定微信", "Relink WeChat");
    }
}

static void button_text(lv_obj_t *button, const char *value)
{
    text(lv_obj_get_child(button, 0), value);
}

static void render(panel_t *p)
{
    system_ui_wechat_phase_t phase = p->view.phase;
    const system_ui_network_snapshot_t *net = &s_ui.network;
    bool offline = !net->sta_connected && phase != SYSTEM_UI_WX_SAVING;
    bool scan = phase == SYSTEM_UI_WX_SCAN && !offline;
    bool code = scan || p->setup;
    bool primary = !offline && !p->setup && phase != SYSTEM_UI_WX_STARTING &&
                   phase != SYSTEM_UI_WX_LOADING && phase != SYSTEM_UI_WX_SAVING;
    bool network = !p->setup && (offline || (!p->view.login && !p->view.operation));
    const char *status = offline ? caption("Wi-Fi 未连接", "Wi-Fi offline") : phase_text(phase);
    char detail[96];
    snprintf(detail, sizeof(detail), "Wi-Fi  %s", net->sta_ssid);
    if (phase == SYSTEM_UI_WX_CONFIRM) {
        strlcpy(detail, p->view.account, sizeof(detail));
    }
    if (offline) {
        strlcpy(detail, caption("请先连接网络", "Set up Wi-Fi first"), sizeof(detail));
    }
    if (p->setup) {
        const char *ip = net->sta_connected ? net->sta_ip : net->ap_ip;
        status = net->sta_connected ? caption("扫码进入基本设置", "Scan for settings") :
                 caption("连接热点后扫码", "Join hotspot and scan");
        snprintf(detail, sizeof(detail), "%s  %s", net->sta_connected ? net->sta_ssid : net->ap_ssid, ip);
        snprintf(p->view.qr, sizeof(p->view.qr), "http://%s/", ip);
        if (!*ip || !strcmp(ip, "0.0.0.0")) {
            code = false;
            status = caption("等待网络就绪…", "Waiting for network…");
        }
    }
#if LV_USE_QRCODE
    if (code && strcmp(p->rendered_qr, p->view.qr)) {
        if (lv_qrcode_update(p->qr, p->view.qr, strlen(p->view.qr)) == LV_RESULT_OK) {
            strlcpy(p->rendered_qr, p->view.qr, sizeof(p->rendered_qr));
        } else {
            p->rendered_qr[0] = 0;
            code = false;
            status = caption("二维码显示失败", "Code unavailable");
        }
    }
    lv_obj_set_flag(p->qr, LV_OBJ_FLAG_HIDDEN, !code);
#endif
    uint32_t color = offline || phase == SYSTEM_UI_WX_AUTH_FAILED || phase == SYSTEM_UI_WX_FAILED ||
                     phase == SYSTEM_UI_WX_SAVE_FAILED ? WX_ERROR :
                     phase == SYSTEM_UI_WX_CONNECTED ? WX_GREEN : WX_WARNING;
    int32_t step = p->button_h + p->gap;
    int32_t top = step + p->gap;
    int32_t bottom = s_ui.height - p->gap - step * (primary + network);
    int32_t line = lv_font_get_line_height(lv_obj_get_style_text_font(p->status, 0));
    text(p->title, p->setup ? caption("配网", "Wi-Fi") : caption("微信", "WeChat"));
    button_text(p->back, caption("返回", "Back"));
    button_text(p->primary, primary_text(phase));
    button_text(p->network, caption("重新配网", "Set up Wi-Fi"));
    lv_obj_set_flag(p->primary, LV_OBJ_FLAG_HIDDEN, !primary);
    lv_obj_set_flag(p->network, LV_OBJ_FLAG_HIDDEN, !network);
    lv_obj_align(p->primary, LV_ALIGN_BOTTOM_MID, 0, -p->gap - (network ? step : 0));
    text(p->status, status);
    lv_obj_set_style_text_color(p->status, system_ui_color(p->setup ? SYSTEM_UI_COLOR_TEXT : color), 0);
    text(p->detail, detail);
    lv_obj_set_flag(p->detail, LV_OBJ_FLAG_HIDDEN, scan);
    int32_t y = code ? top : (top + bottom - 2 * line - p->gap) / 2;
    if (p->badge) {
        bool badge = !code && !p->setup && bottom - top >= p->badge_side + 2 * line + 4 * p->gap;
        lv_obj_set_flag(p->badge, LV_OBJ_FLAG_HIDDEN, !badge);
        if (badge) {
            y += (p->badge_side + p->gap) / 2;
            lv_obj_align(p->badge, LV_ALIGN_TOP_MID, 0, y - p->gap - p->badge_side);
        }
    }
    lv_obj_align(p->status, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_align(p->detail, LV_ALIGN_TOP_MID, 0, code ? bottom - line : y + line + p->gap);
}

static void queue_action(panel_t *p, system_ui_wechat_action_t action)
{
    if (s_ui.event_task_stop || p->setup ||
            (p->running && (action == SYSTEM_UI_WECHAT_READ || p->action != SYSTEM_UI_WECHAT_READ))) {
        return;
    }
    if (p->queued) {
        if (p->action == SYSTEM_UI_WECHAT_READ) {
            p->action = action;
        }
        return;
    }
    p->action = action;
    p->queued = system_ui_post_work_event(&(system_ui_work_event_t) {
        .type = SYSTEM_UI_WORK_EVENT_WECHAT
    }, 0) == ESP_OK;
}

static void refresh(lv_timer_t *timer)
{
    panel_t *p = lv_timer_get_user_data(timer);
    if (p->setup) {
        render(p);
    } else {
        queue_action(p, SYSTEM_UI_WECHAT_READ);
    }
}

void system_ui_wechat_work(void)
{
    while (system_ui_lock() != ESP_OK) {
        if (s_ui.event_task_stop) {
            return;
        }
    }
    panel_t *p = s_ui.wechat_panel;
    if (!p || !p->queued || !s_ui.started) {
        system_ui_unlock();
        return;
    }
    p->queued = false;
    p->running = true;
    system_ui_wechat_view_t view = p->view;
    system_ui_wechat_action_t action = p->action;
    system_ui_unlock();

    s_ui.wechat(s_ui.wechat_ctx, action, &view);

    while (system_ui_lock() != ESP_OK) {
        if (s_ui.event_task_stop) {
            return;
        }
    }
    // A newly opened page has no running request, even when its address was reused.
    p = s_ui.wechat_panel;
    if (p && p->running) {
        p->running = false;
        p->view = view;
        render(p);
    }
    system_ui_unlock();
}

static void cancel_if_active(panel_t *p)
{
    if ((p->view.login || p->running) && s_ui.event_queue && !s_ui.event_task_stop) {
        // A full queue already guarantees a wakeup. Cancellation precedes the next request.
        atomic_store(&s_ui.wechat_cancel, true);
        (void)system_ui_post_work_event(&(system_ui_work_event_t) {
            .type = SYSTEM_UI_WORK_EVENT_WECHAT
        }, 0);
    }
}

void system_ui_wechat_delete_locked(void)
{
    panel_t *p = s_ui.wechat_panel;
    if (!p) {
        return;
    }
    s_ui.wechat_panel = NULL;
    if (p->timer) {
        lv_timer_delete(p->timer);
    }
    if (p->root) {
        lv_obj_delete(p->root);
    }
    cancel_if_active(p);
    free(p);
}

void system_ui_wechat_language_locked(void)
{
    for (system_ui_launcher_app_t *a = s_ui.launcher_apps; a; a = a->next) {
        if (a->wechat && a->native_label) {
            text(a->native_label, caption("微信", "WeChat"));
        }
    }
    if (s_ui.wechat_panel) {
        render(s_ui.wechat_panel);
    }
}

static void clicked(lv_event_t *event)
{
    panel_t *p = s_ui.wechat_panel;
    lv_obj_t *button = lv_event_get_current_target(event);
    if (!p) {
        return;
    }
    if (button == p->back) {
        if (p->setup) {
            p->setup = false;
            render(p);
        } else {
            system_ui_wechat_delete_locked();
        }
    } else if (button == p->network) {
#if CONFIG_SYSTEM_UI_HOME_LOBSTER
        if (s_ui.home_lobster) {
            system_ui_home_lobster_show_network_locked();
            if (system_ui_home_lobster_network_visible_locked()) {
                system_ui_wechat_delete_locked();
                lv_tileview_set_tile(s_ui.tileview, s_ui.home_tile, LV_ANIM_OFF);
                system_ui_home_update_locked();
                return;
            }
        }
#endif
        cancel_if_active(p);
        p->view = (system_ui_wechat_view_t) {
            0
        };
        p->running = p->queued = false;
        p->setup = true;
        render(p);
    } else if (button == p->primary && s_ui.network.sta_connected) {
        queue_action(p, p->view.phase == SYSTEM_UI_WX_CONFIRM ? SYSTEM_UI_WECHAT_SAVE : SYSTEM_UI_WECHAT_START);
    }
}

static lv_obj_t *label(lv_obj_t *parent, int32_t width, uint32_t color)
{
    lv_obj_t *obj = lv_label_create(parent);
    if (obj) {
        system_ui_apply_font(obj);
        lv_obj_set_width(obj, width);
        lv_label_set_long_mode(obj, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(obj, system_ui_color(color), 0);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    }
    return obj;
}

static lv_obj_t *button(panel_t *p, int32_t width, bool primary)
{
    lv_obj_t *obj = lv_obj_create(p->root);
    if (!obj || !lv_obj_add_event_cb(obj, clicked, LV_EVENT_CLICKED, NULL)) {
        return NULL;
    }
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, width, p->button_h);
    lv_obj_set_style_bg_color(obj, system_ui_color(primary ? WX_GREEN : SYSTEM_UI_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_set_style_radius(obj, p->button_h / 3, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    system_ui_add_click_feedback(obj);
    lv_obj_t *title = label(obj, width - 6, primary ? 0x042a1d : SYSTEM_UI_COLOR_TEXT);
    if (!title) {
        return NULL;
    }
    lv_obj_center(title);
    return obj;
}

esp_err_t system_ui_wechat_show_locked(void)
{
    if (!s_ui.wechat || !s_ui.home_screen || s_ui.wechat_panel) {
        return ESP_ERR_INVALID_STATE;
    }
    panel_t *p = calloc(1, sizeof(*p));
    if (!p) {
        return ESP_ERR_NO_MEM;
    }
    s_ui.wechat_panel = p;
    int32_t w = s_ui.width, h = s_ui.height;
    p->gap = system_ui_clamp_i32(h / 36, 4, 14);
    p->button_h = system_ui_clamp_i32(h / 7, 30, 54);
    int32_t width = system_ui_min_i32(w - 4 * p->gap, WX_BUTTON_MAX);
    int32_t back_w = system_ui_min_i32(w / 3, 94);
    p->root = lv_obj_create(s_ui.home_screen);
    if (!p->root) {
        goto failed;
    }
    lv_obj_remove_style_all(p->root);
    lv_obj_set_size(p->root, w, h);
    lv_obj_remove_flag(p->root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(p->root, system_ui_color(SYSTEM_UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(p->root, LV_OPA_COVER, 0);
    p->back = button(p, back_w, false);
    p->title = label(p->root, w - back_w - 3 * p->gap, SYSTEM_UI_COLOR_TEXT);
    p->status = label(p->root, w - 2 * p->gap, SYSTEM_UI_COLOR_TEXT);
    p->detail = label(p->root, w - 2 * p->gap, SYSTEM_UI_COLOR_MUTED);
    p->primary = button(p, width, true);
    p->network = button(p, width, false);
    if (!p->back || !p->title || !p->status || !p->detail || !p->primary || !p->network) {
        goto failed;
    }
    lv_obj_align(p->back, LV_ALIGN_TOP_LEFT, p->gap, p->gap);
    if (w >= 320) {
        lv_obj_set_width(p->title, w - 2 * (back_w + 2 * p->gap));
        lv_obj_align(p->title, LV_ALIGN_TOP_MID, 0, p->gap +
                     (p->button_h - lv_font_get_line_height(lv_obj_get_style_text_font(p->title, 0))) / 2);
    } else {
        lv_obj_align_to(p->title, p->back, LV_ALIGN_OUT_RIGHT_MID, p->gap, 0);
    }
    lv_obj_align(p->network, LV_ALIGN_BOTTOM_MID, 0, -p->gap);
#if LV_USE_QRCODE
    p->qr = lv_qrcode_create(p->root);
    if (!p->qr) {
        goto failed;
    }
    int32_t line = lv_font_get_line_height(lv_obj_get_style_text_font(p->status, 0));
    int32_t available = h - p->button_h - 5 * p->gap - line - system_ui_max_i32(line, p->button_h);
    int32_t side = system_ui_min_i32(WX_QR_MAX, system_ui_min_i32(w - 2 * p->gap, available));
    lv_qrcode_set_size(p->qr, system_ui_max_i32(1, side));
    lv_qrcode_set_dark_color(p->qr, lv_color_black());
    lv_qrcode_set_light_color(p->qr, lv_color_white());
    lv_qrcode_set_quiet_zone(p->qr, true);
    lv_obj_align(p->qr, LV_ALIGN_TOP_MID, 0, p->button_h + 3 * p->gap + line + (available - side) / 2);
#endif
    if (h >= 320 && w >= 240) {
        p->badge_side = system_ui_min_i32(84, system_ui_min_i32(w, h) / 5);
        p->badge = shape(p->root, 0, 0, p->badge_side, p->badge_side, WX_GREEN);
        if (!p->badge || system_ui_wechat_icon_locked(p->badge, p->badge_side) != ESP_OK) {
            goto failed;
        }
        lv_obj_set_style_radius(p->badge, p->badge_side / 4, 0);
    }
    p->timer = lv_timer_create(refresh, WX_REFRESH_MS, p);
    if (!p->timer) {
        goto failed;
    }
    render(p);
    queue_action(p, SYSTEM_UI_WECHAT_READ);
    return ESP_OK;

failed:
    system_ui_wechat_delete_locked();
    return ESP_ERR_NO_MEM;
}
