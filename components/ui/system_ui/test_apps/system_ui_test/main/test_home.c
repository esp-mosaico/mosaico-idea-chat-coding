/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "claw_test_runner.h"
#include "esp_heap_caps.h"
#include "lobster_playback.h"
#include "system_ui_private.h"
#include "src/misc/lv_timer_private.h"
#include "unity.h"

system_ui_state_t s_ui;
static bool s_home_test_active;
static system_ui_agent_activity_t s_agent;
static uint32_t s_now_ms;
static uint32_t s_random_number;
static unsigned s_activity_reads;
static bool s_framebuffer_oom;
static bool s_native_buffer_only;
static bool s_display_exclusive;
static bool s_snapshot_busy;
static bool s_modal;
static bool s_raw_active;
static unsigned s_voice_gestures;
static uint16_t s_display_buffer[480 * 40];
static uint8_t s_refreshed_pixels[480][480];
static bool s_track_refresh;
static lv_point_t s_pointer_position;
static lv_indev_state_t s_pointer_state;

uint32_t __real_esp_random(void);
int64_t __real_esp_timer_get_time(void);
const char *__real_esp_err_to_name(esp_err_t err);
void *__real_heap_caps_malloc(size_t bytes, uint32_t caps);
void __real_display_service_set_default_screen_locked(lv_obj_t *screen);
bool __real_display_service_has_exclusive_session(void);

uint32_t __wrap_esp_random(void)
{
    if (!s_home_test_active) {
        return __real_esp_random();
    }
    return s_random_number;
}

int64_t __wrap_esp_timer_get_time(void)
{
    if (!s_home_test_active) {
        return __real_esp_timer_get_time();
    }
    return s_now_ms * INT64_C(1000);
}

void *__wrap_heap_caps_malloc(size_t bytes, uint32_t caps)
{
    if (!s_home_test_active) {
        return __real_heap_caps_malloc(bytes, caps);
    }
    if (caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
        size_t native_bytes = LOBSTER_SURFACE_PIXELS * (sizeof(uint16_t) + (system_ui_wish_mode() ? sizeof(lv_opa_t) : 0));
        if (s_framebuffer_oom || (s_native_buffer_only && bytes > native_bytes)) {
            return NULL;
        }
        return malloc(bytes);
    }
    return __real_heap_caps_malloc(bytes, caps);
}

const char *__wrap_esp_err_to_name(esp_err_t err)
{
    if (!s_home_test_active) {
        return __real_esp_err_to_name(err);
    }
    assert(err == ESP_ERR_NO_MEM);
    return "ESP_ERR_NO_MEM";
}

void __wrap_display_service_set_default_screen_locked(lv_obj_t *screen)
{
    if (!s_home_test_active) {
        __real_display_service_set_default_screen_locked(screen);
    }
    (void)screen;
}

bool __wrap_display_service_has_exclusive_session(void)
{
    if (!s_home_test_active) {
        return __real_display_service_has_exclusive_session();
    }
    return s_display_exclusive;
}

bool __wrap_display_service_has_exclusive_raw_session_locked(void)
{
    return s_raw_active;
}

void __wrap_display_service_set_modal_touch_locked(bool visible)
{
    s_modal = visible;
}

esp_err_t system_ui_lock(void)
{
    return ESP_OK;
}

void system_ui_unlock(void) {}

void system_ui_load_screen_locked(lv_obj_t *screen)
{
    lv_screen_load(screen);
}

void system_ui_add_click_feedback(lv_obj_t *obj)
{
    (void)obj;
}

esp_err_t system_ui_launcher_load_locked(void)
{
    s_ui.launcher_app_count = 1;
    return ESP_OK;
}

esp_err_t system_ui_launcher_create_pages_locked(void)
{
    s_ui.launcher_first_tile = system_ui_add_tile_locked(1, LV_DIR_LEFT);
    return s_ui.launcher_first_tile ? ESP_OK : ESP_ERR_NO_MEM;
}

void system_ui_launcher_delete_locked(void) {}

esp_err_t system_ui_post_work_event(const system_ui_work_event_t *event, TickType_t ticks)
{
    if (event->type == SYSTEM_UI_WORK_EVENT_VOICE_OPEN) {
        ++s_voice_gestures;
    }
    (void)ticks;
    return ESP_OK;
}

static esp_err_t read_agent(system_ui_agent_activity_t *out, void *ctx)
{
    (void)ctx;
    ++s_activity_reads;
    if (s_snapshot_busy) {
        return ESP_ERR_NOT_FINISHED;
    }
    *out = s_agent;
    return ESP_OK;
}

static void advance(uint32_t elapsed_ms)
{
    s_now_ms += elapsed_ms;
    lv_tick_inc(elapsed_ms);
    lv_timer_handler();
}

static void refresh_done(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    (void)pixels;
    if (s_track_refresh) {
        assert(area->x1 >= 0 && area->x2 < 480 && area->y1 >= 0 && area->y2 < 480);
        for (int32_t y = area->y1; y <= area->y2; ++y) {
            memset(&s_refreshed_pixels[y][area->x1], 1, lv_area_get_width(area));
        }
    }
    lv_display_flush_ready(display);
}

static void read_pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = s_pointer_position;
    data->state = s_pointer_state;
}

static void send_pointer(lv_indev_t *indev, int32_t x, int32_t y, lv_indev_state_t state)
{
    s_pointer_position = (lv_point_t) {
        .x = x, .y = y
    };
    s_pointer_state = state;
    lv_indev_read(indev);
    advance(20);
}

static void tap_and_check_refresh(lv_indev_t *indev, lv_obj_t *content, int32_t y)
{
    send_pointer(indev, 240, y, LV_INDEV_STATE_PRESSED);
    memset(s_refreshed_pixels, 0, sizeof(s_refreshed_pixels));
    s_track_refresh = true;
    send_pointer(indev, 240, y, LV_INDEV_STATE_RELEASED);
    advance(50);
    s_track_refresh = false;

    lv_area_t area;
    lv_obj_get_coords(content, &area);
    for (int32_t row = area.y1; row <= area.y2; ++row) {
        for (int32_t col = area.x1; col <= area.x2; ++col) {
            TEST_ASSERT_TRUE(s_refreshed_pixels[row][col]);
        }
    }
}

static unsigned check_damage(lv_display_t *display, uint32_t elapsed_ms, int32_t dx);

static void test_network_view(lv_display_t *display)
{
    lv_obj_t *image = lv_obj_get_child(s_ui.home_tile, 0);
    lv_obj_t *caption = lv_obj_get_child(s_ui.home_tile, 1);
    lv_obj_t *content = lv_obj_get_child(s_ui.home_tile, 2);
    s_ui.network = (system_ui_network_snapshot_t) {
        .sta_connected = true, .sta_ssid = "Office", .sta_ip = "192.168.1.42",
    };

    lv_indev_t *indev = lv_indev_create();
    TEST_ASSERT_NOT_NULL(indev);
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(indev, display);
    lv_indev_set_read_cb(indev, read_pointer);
    lv_indev_set_mode(indev, LV_INDEV_MODE_EVENT);

    tap_and_check_refresh(indev, content, 240);
    TEST_ASSERT_TRUE(lv_obj_has_flag(image, LV_OBJ_FLAG_HIDDEN));
    // A hidden image can still consume CPU without causing a display flush.
    // A pose change on the network page must leave its pixels untouched.
    const lv_image_dsc_t *source = lv_image_get_src(image);
    uint8_t *saved = malloc(source->data_size);
    TEST_ASSERT_NOT_NULL(saved);
    memcpy(saved, source->data, source->data_size);
    s_agent.phase = SYSTEM_UI_AGENT_WORKING;
    advance(500);
    bool unchanged = memcmp(saved, source->data, source->data_size) == 0;
    free(saved);
    TEST_ASSERT_TRUE(unchanged);
    s_agent.phase = SYSTEM_UI_AGENT_IDLE;
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    TEST_ASSERT_TRUE(lv_obj_is_visible(caption));
    TEST_ASSERT_FALSE(lv_obj_is_visible(s_ui.time_label));
    TEST_ASSERT_FALSE(lv_obj_is_visible(s_ui.date_label));
    lv_obj_t *qr = lv_obj_get_child(content, 0);
    lv_obj_t *info = lv_obj_get_child(content, 1);
    lv_obj_t *hint = lv_obj_get_child(info, 0);
    lv_obj_t *note = lv_obj_get_child(info, 1);
    lv_obj_t *labels = lv_obj_get_child(info, 2);
    lv_obj_t *address = lv_obj_get_child(labels, 1);
    TEST_ASSERT_TRUE(lv_obj_is_visible(qr));
    TEST_ASSERT_TRUE(lv_obj_get_width(qr) <= CHRISTMAS_QR_SIDE);
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(note), "same Wi-Fi"));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(hint), "console"));
    TEST_ASSERT_EQUAL_STRING("Office", lv_label_get_text(lv_obj_get_child(labels, 0)));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(address), s_ui.network.sta_ip));
    lv_area_t code_area, hint_area, labels_area;
    lv_obj_get_coords(qr, &code_area);
    lv_obj_get_coords(hint, &hint_area);
    lv_obj_get_coords(labels, &labels_area);
    TEST_ASSERT_TRUE(code_area.y2 < hint_area.y1 && hint_area.y2 < labels_area.y1);
    TEST_ASSERT_TRUE(labels_area.y2 < (int32_t)s_ui.height - CHRISTMAS_FOOTER);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Working on it" : "Agent working", lv_label_get_text(caption));
    s_ui.network = (system_ui_network_snapshot_t) {
        0
    };
    system_ui_home_update_locked();
    advance(50);
    TEST_ASSERT_FALSE(lv_obj_is_visible(qr));
    TEST_ASSERT_FALSE(lv_obj_is_visible(hint));
    TEST_ASSERT_FALSE(lv_obj_is_visible(address));
    s_ui.network = (system_ui_network_snapshot_t) {
        .ap_ssid = "An access point with a long name", .ap_ip = "192.168.4.1", .ap_credentials_available = true,
    };
    system_ui_home_update_locked();
    advance(50);
    TEST_ASSERT_TRUE(lv_obj_is_visible(qr));
    TEST_ASSERT_TRUE(lv_obj_is_visible(address));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(address), s_ui.network.ap_ip));
    lv_area_t name_bounds, ip_bounds;
    lv_obj_get_coords(lv_obj_get_child(labels, 0), &name_bounds);
    lv_obj_get_coords(address, &ip_bounds);
    lv_obj_get_coords(hint, &hint_area);
    TEST_ASSERT_TRUE(hint_area.y2 < name_bounds.y1 && name_bounds.y2 < ip_bounds.y1);
    TEST_ASSERT_TRUE(name_bounds.x1 >= labels_area.x1 && name_bounds.x2 <= labels_area.x2);
    TEST_ASSERT_TRUE(ip_bounds.x2 <= labels_area.x2);
    TEST_ASSERT_TRUE(ip_bounds.y2 < (int32_t)s_ui.height - CHRISTMAS_FOOTER);
#else
    TEST_ASSERT_TRUE(lv_obj_has_flag(caption, LV_OBJ_FLAG_HIDDEN));
    TEST_ASSERT_EQUAL_UINT(4, lv_obj_get_child_count(content));
    TEST_ASSERT_FALSE(lv_obj_has_flag(lv_obj_get_child(content, 0), LV_OBJ_FLAG_HIDDEN));
    TEST_ASSERT_EQUAL_STRING("Join Office", lv_label_get_text(lv_obj_get_child(content, 1)));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(lv_obj_get_child(content, 2)), "console"));
    lv_obj_t *address = lv_obj_get_child(content, 3);
    TEST_ASSERT_EQUAL_STRING("http://192.168.1.42/", lv_label_get_text(address));
#endif

    // A short reversal must repaint the QR view, including the old label bounds.
    TEST_ASSERT_LESS_THAN(s_ui.width * s_ui.height, check_damage(display, 0, -24));
    TEST_ASSERT_LESS_THAN(s_ui.width * s_ui.height, check_damage(display, 0, 24));

    lv_area_t address_area;
    lv_obj_get_coords(address, &address_area);
    int32_t y = (address_area.y1 + address_area.y2) / 2;
    lv_timer_t *read = lv_indev_get_read_timer(indev);
    lv_timer_t *refresh = lv_display_get_refr_timer(display);
    lv_timer_t *animation = lv_anim_get_timer();
    uint32_t read_ms = read->period, refresh_ms = refresh->period, animation_ms = animation->period;
    // The active timers speed up only during the drag and snap. Also verify
    // restoration of a non-default input rate.
    lv_timer_set_period(read, read_ms + 1);
    for (int32_t x = 416; x >= 64; x -= 32) {
        send_pointer(indev, x, y, LV_INDEV_STATE_PRESSED);
    }
    TEST_ASSERT_LESS_THAN_UINT32(read_ms, read->period);
    TEST_ASSERT_LESS_THAN_UINT32(refresh_ms, refresh->period);
    TEST_ASSERT_LESS_THAN_UINT32(animation_ms, animation->period);
    send_pointer(indev, 64, y, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_EQUAL_UINT32(read_ms + 1, read->period);
    TEST_ASSERT_LESS_THAN_UINT32(refresh_ms, refresh->period);
    for (int i = 0; i < 30; ++i) {
        advance(20);
    }
    TEST_ASSERT_EQUAL_PTR(s_ui.launcher_first_tile, lv_tileview_get_tile_active(s_ui.tileview));
    TEST_ASSERT_EQUAL_UINT32(refresh_ms, refresh->period);
    TEST_ASSERT_EQUAL_UINT32(animation_ms, animation->period);

    lv_tileview_set_tile(s_ui.tileview, s_ui.home_tile, LV_ANIM_OFF);
    advance(50);
    TEST_ASSERT_TRUE(lv_obj_is_visible(address));
    tap_and_check_refresh(indev, content, y);
    TEST_ASSERT_FALSE(lv_obj_has_flag(image, LV_OBJ_FLAG_HIDDEN));
    TEST_ASSERT_FALSE(lv_obj_has_flag(caption, LV_OBJ_FLAG_HIDDEN));
    TEST_ASSERT_TRUE(lv_obj_is_visible(s_ui.time_label));
    TEST_ASSERT_TRUE(lv_obj_is_visible(s_ui.date_label));
    TEST_ASSERT_EQUAL_UINT(0, lv_obj_get_child_count(content));
    s_ui.network = (system_ui_network_snapshot_t) {
        .sta_connected = true, .sta_ssid = "Office", .sta_ip = "192.168.1.42",
    };
    system_ui_home_update_locked();
    TEST_ASSERT_TRUE(lv_obj_is_visible(image));
    lv_indev_delete(indev);
}

static void finish(system_ui_agent_result_t result)
{
    s_agent.phase = SYSTEM_UI_AGENT_IDLE;
    s_agent.last_result = result;
    s_agent.completed_at_us = __wrap_esp_timer_get_time();
    s_agent.active_subagents = 0;
    ++s_agent.completion_seq;
}

static void check_composition(void)
{
    lv_draw_buf_t *snapshot = lv_snapshot_take(s_ui.home_screen, LV_COLOR_FORMAT_RGB565);
    TEST_ASSERT_NOT_NULL(snapshot);
    TEST_ASSERT_EQUAL(480, snapshot->header.w);
    TEST_ASSERT_EQUAL(480, snapshot->header.h);
    unsigned red_pixels = 0;
    for (unsigned y = 0; y < snapshot->header.h; ++y) {
        const uint16_t *row = (const uint16_t *)(snapshot->data + y * snapshot->header.stride);
        for (unsigned x = 0; x < snapshot->header.w; ++x) {
            unsigned red = ((row[x] >> 11) & 31) * 255 / 31;
            unsigned green = ((row[x] >> 5) & 63) * 255 / 63;
            unsigned blue = (row[x] & 31) * 255 / 31;
            if (red > 140 && red > green * 2 && red > blue * 2) {
                TEST_ASSERT_TRUE(x >= 80 && x < 400 && y >= 104 && y < 408);
                ++red_pixels;
            }
        }
    }
    TEST_ASSERT_GREATER_THAN(15000U, red_pixels);
    lv_draw_buf_destroy(snapshot);
}

// Compare full renders to the actual partial flushes. Every pixel that changes
// must be repainted, including the trailing edge when the character jumps.
static unsigned check_damage(lv_display_t *display, uint32_t elapsed_ms, int32_t dx)
{
    lv_refr_now(display);
    lv_draw_buf_t *before = lv_snapshot_take(s_ui.home_screen, LV_COLOR_FORMAT_RGB565);
    TEST_ASSERT_NOT_NULL(before);
    memset(s_refreshed_pixels, 0, sizeof(s_refreshed_pixels));
    s_track_refresh = true;
    if (dx) {
        lv_obj_scroll_by(s_ui.tileview, dx, 0, LV_ANIM_OFF);
    } else {
        advance(elapsed_ms);
    }
    lv_refr_now(display);
    s_track_refresh = false;
    lv_draw_buf_t *after = lv_snapshot_take(s_ui.home_screen, LV_COLOR_FORMAT_RGB565);
    TEST_ASSERT_NOT_NULL(after);
    unsigned changed = 0, missed = 0, flushed = 0;
    for (unsigned y = 0; y < before->header.h; ++y) {
        const uint16_t *a = (const uint16_t *)(before->data + y * before->header.stride);
        const uint16_t *b = (const uint16_t *)(after->data + y * after->header.stride);
        for (unsigned x = 0; x < before->header.w; ++x) {
            flushed += s_refreshed_pixels[y][x];
            if (a[x] != b[x]) {
                ++changed;
                missed += !s_refreshed_pixels[y][x];
            }
        }
    }
    lv_draw_buf_destroy(before);
    lv_draw_buf_destroy(after);
    TEST_ASSERT_GREATER_THAN(0U, changed);
    TEST_ASSERT_EQUAL_UINT(0, missed);
    return flushed;
}

static void check_motion_damage(lv_display_t *display, uint32_t elapsed_ms)
{
    TEST_ASSERT_LESS_THAN(LOBSTER_SURFACE_PIXELS * 4, check_damage(display, elapsed_ms, 0));
}

static void test_setup_home(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_create_home_locked(true));
    lv_obj_t *image = lv_obj_get_child(s_ui.home_tile, 0);
    lv_obj_t *content = lv_obj_get_child(s_ui.home_tile, 2);
    lv_obj_t *qr = lv_obj_get_child(content, 0);
    lv_obj_t *hint = system_ui_wish_mode() ? lv_obj_get_child(lv_obj_get_child(content, 1), 0) : lv_obj_get_child(content, 1);
    TEST_ASSERT_TRUE(lv_obj_has_flag(image, LV_OBJ_FLAG_HIDDEN));
    TEST_ASSERT_TRUE(lv_obj_check_type(qr, &lv_qrcode_class));
    TEST_ASSERT_TRUE(lv_obj_has_flag(qr, LV_OBJ_FLAG_HIDDEN));

    // Wi-Fi starts after the UI. Never suggest scanning until credentials are available.
    s_ui.network = (system_ui_network_snapshot_t) {
        .ap_ssid = "esp-claw-ABCDEF", .ap_ip = "192.168.4.1",
    };
    system_ui_home_update_locked();
    advance(50);
    TEST_ASSERT_FALSE(lv_obj_is_visible(qr));
    TEST_ASSERT_FALSE(lv_obj_is_visible(hint));
    s_ui.network.ap_credentials_available = true;
    system_ui_home_update_locked();
    advance(50);
    TEST_ASSERT_TRUE(lv_obj_is_visible(qr));
    // The initial App registry scan rebuilds the home screen.
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_reload_home());
    advance(50);
    content = lv_obj_get_child(s_ui.home_tile, 2);
    qr = lv_obj_get_child(content, 0);
    TEST_ASSERT_NOT_NULL(qr);
    TEST_ASSERT_TRUE(lv_obj_is_visible(qr));
    hint = system_ui_wish_mode() ? lv_obj_get_child(lv_obj_get_child(content, 1), 0) : lv_obj_get_child(content, 1);
    TEST_ASSERT_TRUE(lv_obj_is_visible(hint));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(hint), "join"));
    TEST_ASSERT_TRUE(lv_obj_get_y(qr) >= 0);
    TEST_ASSERT_TRUE(lv_obj_get_scroll_bottom(content) <= 0);

    s_ui.font = (lv_font_t *)lv_font_get_default();
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_ZH_CN));
    advance(50);
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(hint), "热点"));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(hint), "手动"));
    lv_obj_t *labels = system_ui_wish_mode() ? lv_obj_get_child(lv_obj_get_child(content, 1), 2) : content;
    lv_obj_t *setup = lv_obj_get_child(labels, -1);
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(setup), s_ui.network.ap_ip));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(setup), "基本设置"));
    TEST_ASSERT_TRUE(lv_obj_get_y(qr) >= 0);
    TEST_ASSERT_TRUE(lv_obj_get_scroll_bottom(content) <= 0);
    s_ui.network = (system_ui_network_snapshot_t) {
        .sta_connected = true, .sta_ssid = "Office", .sta_ip = "192.168.1.42",
    };
    system_ui_home_update_locked();
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(hint), "控制台"));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(setup), s_ui.network.sta_ip));
    TEST_ASSERT_NULL(strstr(lv_label_get_text(setup), "基本设置"));
    TEST_ASSERT_TRUE(lv_obj_is_visible(qr));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    s_ui.font = NULL;
    system_ui_delete_home_locked();
}

static void mock_wechat(void *ctx, system_ui_wechat_action_t action, system_ui_wechat_view_t *view)
{
    system_ui_wechat_phase_t *phase = ctx;
    if (action == SYSTEM_UI_WECHAT_START) {
        *phase = SYSTEM_UI_WX_SCAN;
        view->login = true;
        strcpy(view->qr, "https://example.org/link");
    } else if (action == SYSTEM_UI_WECHAT_SAVE) {
        TEST_ASSERT_EQUAL(SYSTEM_UI_WX_CONFIRM, view->phase);
        *phase = SYSTEM_UI_WX_SAVING;
        view->login = false;
    }
    view->phase = *phase;
}

static void test_wechat_panel(void)
{
    system_ui_wechat_phase_t phase = SYSTEM_UI_WX_UNBOUND;
    s_ui.wechat = mock_wechat;
    s_ui.wechat_ctx = &phase;
    s_ui.network = (system_ui_network_snapshot_t) {
        .sta_connected = true, .sta_ssid = "Lab"
    };
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_wechat_show_locked());
    system_ui_wechat_work();
    lv_obj_t *page = lv_obj_get_child(s_ui.home_screen, -1);
    lv_obj_t *status = lv_obj_get_child(page, 2);
    lv_obj_t *primary = lv_obj_get_child(page, 4);
    lv_obj_t *network = lv_obj_get_child(page, 5);
    lv_obj_t *qr = lv_obj_get_child(page, 6);
    TEST_ASSERT_EQUAL_STRING("Not linked", lv_label_get_text(status));
    TEST_ASSERT_NOT_NULL(strstr(lv_label_get_text(lv_obj_get_child(page, 3)), "Lab"));
    lv_obj_send_event(primary, LV_EVENT_CLICKED, NULL);
    system_ui_wechat_work();
    lv_obj_update_layout(page);
    TEST_ASSERT_TRUE(lv_obj_is_visible(qr));
    TEST_ASSERT_FALSE(lv_obj_is_visible(network));
    TEST_ASSERT_TRUE(lv_obj_get_y(qr) >= lv_obj_get_y(status) + lv_obj_get_height(status));
    TEST_ASSERT_TRUE(lv_obj_get_y(qr) + lv_obj_get_height(qr) <= lv_obj_get_y(primary));
    phase = SYSTEM_UI_WX_CONFIRM;
    advance(1000);
    system_ui_wechat_work();
    TEST_ASSERT_FALSE(lv_obj_is_visible(qr));
    TEST_ASSERT_EQUAL_STRING("Confirm link", lv_label_get_text(lv_obj_get_child(primary, 0)));
    lv_obj_send_event(primary, LV_EVENT_CLICKED, NULL);
    system_ui_wechat_work();
    TEST_ASSERT_EQUAL_STRING("Saving…", lv_label_get_text(status));
    phase = SYSTEM_UI_WX_CONNECTED;
    advance(1000);
    system_ui_wechat_work();
    TEST_ASSERT_EQUAL_STRING("Connected", lv_label_get_text(status));
    s_ui.network.sta_connected = false;
    advance(1000);
    system_ui_wechat_work();
    TEST_ASSERT_FALSE(lv_obj_is_visible(primary));
    TEST_ASSERT_TRUE(lv_obj_is_visible(network));
    lv_obj_send_event(network, LV_EVENT_CLICKED, NULL);
    TEST_ASSERT_NULL(s_ui.wechat_panel);
    TEST_ASSERT_TRUE(system_ui_home_lobster_network_visible_locked());
    s_ui.wechat = NULL;
    s_ui.wechat_ctx = NULL;
}

static void test_home_layout(int32_t width, int32_t height, bool animated)
{
    lv_display_t *display = lv_display_create(width, height);
    TEST_ASSERT_NOT_NULL(display);
    lv_display_set_default(display);
    lv_display_set_buffers(display, s_display_buffer, NULL, sizeof(s_display_buffer), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, refresh_done);
    s_ui = (system_ui_state_t) {
        .width = width, .height = height, .started = true, .get_agent_activity = read_agent
    };
    s_agent = (system_ui_agent_activity_t) {
        .phase = SYSTEM_UI_AGENT_IDLE
    };
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_create_home_locked(false));
    TEST_ASSERT_EQUAL(animated, s_ui.home_lobster != NULL);
    advance(50);

    if (animated) {
        lv_obj_t *caption = lv_obj_get_child(s_ui.home_tile, 1);
        TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Waiting for Wi-Fi" : "Agent idle", lv_label_get_text(caption));
        lv_area_t status_area;
        lv_area_t time_area;
        lv_area_t caption_area;
        lv_obj_get_coords(lv_obj_get_parent(s_ui.status_label), &status_area);
        lv_obj_get_coords(s_ui.time_label, &time_area);
        lv_obj_get_coords(caption, &caption_area);
        TEST_ASSERT_TRUE(caption_area.y2 < height && caption_area.x1 >= 0 && caption_area.x2 < width);
        TEST_ASSERT_TRUE(status_area.x2 < time_area.x1 || status_area.y2 < time_area.y1);
        int32_t header_bottom = system_ui_max_i32(status_area.y2, time_area.y2);
        int32_t image_bottom = caption_area.y1;
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
        if (system_ui_christmas_full()) {
            TEST_ASSERT_TRUE(caption_area.x2 < status_area.x1);
            image_bottom = height - CHRISTMAS_FOOTER;
        }
#endif

        lv_draw_buf_t *snapshot = lv_snapshot_take(s_ui.home_screen, LV_COLOR_FORMAT_RGB565);
        TEST_ASSERT_NOT_NULL(snapshot);
        TEST_ASSERT_EQUAL(width, (int32_t)snapshot->header.w);
        TEST_ASSERT_EQUAL(height, (int32_t)snapshot->header.h);
        unsigned red_pixels = 0;
        for (int32_t y = 0; y < height; ++y) {
            const uint16_t *row = (const uint16_t *)(snapshot->data + y * snapshot->header.stride);
            for (int32_t x = 0; x < width; ++x) {
                uint16_t pixel = row[x];
                if ((pixel >> 11) > 18 && ((pixel >> 5) & 63) < 25 && (pixel & 31) < 13) {
                    TEST_ASSERT_TRUE(y > header_bottom && y < image_bottom && x > 0 && x < width - 1);
                    ++red_pixels;
                }
            }
        }
        TEST_ASSERT_GREATER_THAN(2500U, red_pixels);
        lv_draw_buf_destroy(snapshot);
    }
    if (animated) {
        test_wechat_panel();
    }
    system_ui_delete_home_locked();
    if (animated) {
        test_setup_home();
    }
    lv_display_delete(display);
}

typedef struct {
    uint32_t generation;
    unsigned ended, turns;
    const char *pairing_code;
    system_ui_voice_phase_t binding_result, home_phase;
    bool late_reply;
    bool running, disabled, busy;
} voice_t;

static esp_err_t peek_voice(void *ctx, system_ui_voice_phase_t *phase)
{
    voice_t *v = ctx;
    if (v->busy) {
        return ESP_ERR_NOT_FINISHED;
    }
    *phase = v->home_phase;
    return ESP_OK;
}

static esp_err_t open_voice(void *ctx, uint32_t *generation, bool *owned)
{
    voice_t *v = ctx;
    if (v->disabled) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    *owned = !v->running;
    if (*owned) {
        v->running = true;
        ++v->generation;
    }
    *generation = v->generation;
    return ESP_OK;
}

static esp_err_t read_voice(void *ctx, uint32_t generation, system_ui_voice_snapshot_t *out)
{
    voice_t *v = ctx;
    if (v->pairing_code) {
        out->phase = SYSTEM_UI_VOICE_PAIRING;
        strlcpy(out->activation_code, v->pairing_code, sizeof(out->activation_code));
        strlcpy(out->activation_url, "https://voice.example/console", sizeof(out->activation_url));
        return generation == v->generation ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    if (v->binding_result) {
        out->phase = v->binding_result;
        out->error = ESP_ERR_TIMEOUT;
        return ESP_OK;
    }
    out->phase = v->running ? SYSTEM_UI_VOICE_LISTENING : SYSTEM_UI_VOICE_ENDED;
    uint32_t latest = v->turns ? v->turns : 1;
    out->first = latest > SYSTEM_UI_VOICE_TURNS ? latest - SYSTEM_UI_VOICE_TURNS + 1 : 1;
    out->turn = 0;
    if (out->revision < latest) {
        out->turn = ++out->revision;
        snprintf(out->user, sizeof(out->user), "Question %u", (unsigned)out->turn);
        strcpy(out->reply, "It is noon.");
    } else if (v->late_reply && out->revision == latest) {
        out->turn = out->first;
        ++out->revision;
        snprintf(out->user, sizeof(out->user), "Question %u", (unsigned)out->turn);
        strcpy(out->reply, "First line\nSecond line\nThird line.");
        strcpy(out->tool, "apps");
        out->tool_phase = SYSTEM_UI_WORK_DONE;
        out->background_task = 1;
        out->task_phase = SYSTEM_UI_WORK_DONE;
        strcpy(out->result, "Completed task result.");
    }
    out->more = out->revision < latest;
    return generation == v->generation ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t end_voice(void *ctx, uint32_t generation)
{
    voice_t *v = ctx;
    if (v->busy) {
        return ESP_ERR_NOT_FINISHED;
    }
    if (generation != v->generation) {
        return ESP_ERR_INVALID_STATE;
    }
    v->running = false;
    ++v->ended;
    return ESP_OK;
}

static void count_click(lv_event_t *event)
{
    ++*(unsigned *)lv_event_get_user_data(event);
}

static void test_history(lv_indev_t *indev, voice_t *voice)
{
    voice->disabled = false;
    voice->turns = SYSTEM_UI_VOICE_TURNS;
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(false) == ESP_OK);
    for (int i = 0; i < SYSTEM_UI_VOICE_TURNS; ++i) {
        advance(160);
    }
    lv_obj_t *page = lv_obj_get_child(lv_layer_sys(), -1);
    TEST_ASSERT_TRUE(lv_obj_get_width(page) == (int32_t)s_ui.width && lv_obj_get_height(page) == (int32_t)s_ui.height);
    lv_obj_t *body = lv_obj_get_child(page, 0);
    TEST_ASSERT_TRUE(lv_obj_get_child_count(body) == 2 * SYSTEM_UI_VOICE_TURNS);
    TEST_ASSERT_TRUE(lv_obj_get_scroll_bottom(body) == 0);
    lv_obj_t *nav = lv_obj_get_child(page, -2);
    lv_obj_t *action = lv_obj_get_child(page, -1);
    TEST_ASSERT_FALSE(lv_obj_is_visible(nav));
    TEST_ASSERT_INT_WITHIN(1, s_ui.width, 2 * lv_obj_get_x(action) + lv_obj_get_width(action));
    for (int y = 106; y <= 350; y += 20) {
        send_pointer(indev, 180, y, LV_INDEV_STATE_PRESSED);
    }
    send_pointer(indev, 180, 350, LV_INDEV_STATE_RELEASED);
    for (int i = 0; i < 80; ++i) {
        advance(30);
    }
    TEST_ASSERT_TRUE(lv_obj_get_scroll_bottom(body) > 100);
    TEST_ASSERT_TRUE(lv_obj_is_visible(nav));
    TEST_ASSERT_EQUAL_STRING("Latest", lv_label_get_text(lv_obj_get_child(nav, 0)));
    lv_obj_t *anchor = lv_obj_get_child(body, 2 * (SYSTEM_UI_VOICE_TURNS - 4));
    lv_area_t before, after;
    lv_obj_get_coords(anchor, &before);
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_ZH_CN));
    TEST_ASSERT_EQUAL_STRING("回到最新", lv_label_get_text(lv_obj_get_child(nav, 0)));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    TEST_ASSERT_TRUE(voice->running && lv_screen_active() != s_ui.home_screen);
    lv_obj_get_coords(anchor, &after);
    TEST_ASSERT_EQUAL(before.y1, after.y1);
    ++voice->turns; // Evict an old turn while reading.
    advance(200);
    TEST_ASSERT_TRUE(lv_obj_get_child_count(body) == 2 * SYSTEM_UI_VOICE_TURNS);
    lv_obj_get_coords(anchor, &after);
    TEST_ASSERT_TRUE(after.y1 == before.y1);
    // Stop the microphone while reviewing older text. Late task results
    // and revisions above the viewport must not move the reader.
    uint32_t generation = voice->generation;
    send_pointer(indev, 323, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 323, 440, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(s_modal && !voice->running);
    lv_obj_get_coords(anchor, &after);
    TEST_ASSERT_TRUE(after.y1 == before.y1);
    voice->late_reply = true;
    advance(320);
    TEST_ASSERT_TRUE(s_modal && !voice->running && generation == voice->generation);
    lv_obj_get_coords(anchor, &after);
    TEST_ASSERT_TRUE(after.y1 == before.y1);
    TEST_ASSERT_TRUE(!strcmp(lv_label_get_text(lv_obj_get_child(body, -1)), "Completed task result."));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_ZH_CN));
    TEST_ASSERT_EQUAL_STRING("应用  ·  已完成", lv_label_get_text(lv_obj_get_child(body, -3)));
    TEST_ASSERT_EQUAL_STRING("任务 #1  ·  已完成", lv_label_get_text(lv_obj_get_child(body, -2)));
    TEST_ASSERT_EQUAL_STRING("Completed task result.", lv_label_get_text(lv_obj_get_child(body, -1)));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    TEST_ASSERT_EQUAL_STRING("Apps  ·  Done", lv_label_get_text(lv_obj_get_child(body, -3)));
    send_pointer(indev, 100, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 100, 440, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(lv_obj_get_scroll_bottom(body) == 0);
    TEST_ASSERT_FALSE(lv_obj_is_visible(nav));
    TEST_ASSERT_INT_WITHIN(1, s_ui.width, 2 * lv_obj_get_x(action) + lv_obj_get_width(action));
    lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
    advance(320);
    TEST_ASSERT_TRUE(lv_obj_get_scroll_bottom(body) > 100);
    // A rejected restart retains the transcript. A new session replaces it.
    voice->disabled = true;
    send_pointer(indev, 323, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 323, 440, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(s_modal && !voice->running && lv_obj_get_scroll_bottom(body) > 100);
    voice->disabled = voice->late_reply = false;
    voice->turns = 1;
    send_pointer(indev, 323, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 323, 440, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(s_modal && voice->running && generation != voice->generation);
    TEST_ASSERT_TRUE(lv_obj_get_child(lv_layer_sys(), -1) == page && lv_obj_get_child_count(body) == 2);
    TEST_ASSERT_TRUE(lv_obj_get_scroll_y(body) == 0);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(!s_modal && !voice->running);
    voice->running = true;
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(false) == ESP_OK);
    advance(200);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(!s_modal && voice->running);
}

#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
static void test_voice_shortcut(voice_t *voice)
{
    lv_obj_t *label = s_ui.voice_shortcut_label;
    lv_obj_t *button = lv_obj_get_parent(label);
    lv_obj_t *agent = lv_obj_get_child(s_ui.home_tile, 1);
    s_agent.phase = SYSTEM_UI_AGENT_WORKING;
    voice->home_phase = SYSTEM_UI_VOICE_CONNECTING;
    advance(200);
    lv_obj_update_layout(button);
    TEST_ASSERT_EQUAL_STRING("Connecting…", lv_label_get_text(label));
    TEST_ASSERT_TRUE(lv_obj_get_x(label) >= 0 && lv_obj_get_width(label) <= lv_obj_get_width(button));
    voice->home_phase = SYSTEM_UI_VOICE_LISTENING;
    advance(200);
    TEST_ASSERT_EQUAL_STRING("Listening", lv_label_get_text(label));
    s_ui.font = (lv_font_t *)lv_font_get_default();
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_ZH_CN));
    TEST_ASSERT_EQUAL_STRING("我在听", lv_label_get_text(label));
    TEST_ASSERT_EQUAL_STRING("努力中…", lv_label_get_text(agent));
    voice->busy = true;
    voice->home_phase = SYSTEM_UI_VOICE_WAITING;
    advance(200);
    TEST_ASSERT_EQUAL_STRING("我在听", lv_label_get_text(label));
    voice->busy = false;
    advance(200);
    TEST_ASSERT_EQUAL_STRING("想一想…", lv_label_get_text(label));
    voice->home_phase = SYSTEM_UI_VOICE_SPEAKING;
    finish(SYSTEM_UI_AGENT_RESULT_SUCCEEDED);
    advance(200);
    TEST_ASSERT_EQUAL_STRING("正在说话", lv_label_get_text(label));
    TEST_ASSERT_EQUAL_STRING("搞定啦！", lv_label_get_text(agent));
    voice->home_phase = SYSTEM_UI_VOICE_FAILED;
    advance(200);
    TEST_ASSERT_EQUAL_STRING("重新连接", lv_label_get_text(label));
    voice->home_phase = SYSTEM_UI_VOICE_ENDED;
    advance(2000);
    TEST_ASSERT_EQUAL_STRING("许个愿吧", lv_label_get_text(label));
    TEST_ASSERT_EQUAL_STRING("小虾就位", lv_label_get_text(agent));
    s_ui.network.sta_connected = false;
    system_ui_home_update_locked();
    TEST_ASSERT_EQUAL_STRING("等待联网", lv_label_get_text(agent));
    s_ui.network.sta_connected = true;
    system_ui_home_update_locked();
    TEST_ASSERT_EQUAL_STRING("小虾就位", lv_label_get_text(agent));
    TEST_ASSERT_TRUE(!voice->generation && !voice->running && !voice->ended);
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    s_ui.font = NULL;
}
#endif

static void test_voice_panel(lv_display_t *display)
{
    voice_t voice = {.pairing_code = "012345", .home_phase = SYSTEM_UI_VOICE_ENDED};
    s_ui.voice = (system_ui_voice_config_t) {
        .open = open_voice, .read = read_voice, .end = end_voice, .peek = peek_voice, .user_ctx = &voice,
    };
    TEST_ASSERT_TRUE(system_ui_reload_home() == ESP_OK);
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(indev, display);
    lv_indev_set_read_cb(indev, read_pointer);
    advance(50);
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    lv_obj_t *shortcut = lv_obj_get_child(s_ui.home_tile, -1);
    lv_obj_t *name = lv_obj_get_child(shortcut, 0);
    TEST_ASSERT_EQUAL_STRING("Make a wish", lv_label_get_text(name));
    TEST_ASSERT_TRUE(lv_obj_get_x(name) >= 0 && lv_obj_get_x(name) + lv_obj_get_width(name) <= lv_obj_get_width(shortcut));
    TEST_ASSERT_TRUE(lv_obj_get_height(name) <= lv_obj_get_height(shortcut));
    test_voice_shortcut(&voice);
    send_pointer(indev, 240, 240, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 240, 240, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_FALSE(lv_obj_is_visible(s_ui.time_label));
    send_pointer(indev, 240, 438, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 240, 438, LV_INDEV_STATE_RELEASED);
#else
    send_pointer(indev, 72, 38, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 72, 38, LV_INDEV_STATE_RELEASED);
#endif
    TEST_ASSERT_TRUE(voice.running && s_modal && lv_screen_active() == s_ui.home_screen);
    lv_obj_t *page = lv_obj_get_child(lv_layer_sys(), -1);
    lv_obj_t *empty = lv_obj_get_child(page, 1);
    unsigned hidden_reads = s_activity_reads;
    advance(600);
    TEST_ASSERT_EQUAL_UINT(hidden_reads, s_activity_reads);
    lv_obj_t *guide = lv_obj_get_child(page, -1);
    lv_obj_t *row = lv_obj_get_child(lv_obj_get_child(guide, 0), 1);
    lv_obj_t *qr = lv_obj_get_child(row, 0);
    lv_obj_t *url = lv_obj_get_child(lv_obj_get_child(row, 1), 1);
    lv_obj_t *code = lv_obj_get_child(lv_obj_get_child(guide, 1), 1);
    TEST_ASSERT_TRUE(lv_obj_check_type(qr, &lv_qrcode_class) && lv_obj_is_visible(qr));
    TEST_ASSERT_TRUE(lv_obj_is_visible(code) && lv_obj_is_visible(url));
    TEST_ASSERT_EQUAL_STRING("012345", lv_label_get_text(code));
    TEST_ASSERT_EQUAL_STRING("https://voice.example/console", lv_label_get_text(url));
    // Use a font handle to exercise both label selections in the headless fixture.
    s_ui.font = (lv_font_t *)lv_font_get_default();
    uint32_t generation = voice.generation;
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_ZH_CN));
    TEST_ASSERT_EQUAL_STRING("绑定小智", lv_label_get_text(lv_obj_get_child(page, 4)));
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "许个愿吧" : "小智", lv_label_get_text(s_ui.voice_shortcut_label));
    TEST_ASSERT_EQUAL_STRING("012345", lv_label_get_text(code));
    TEST_ASSERT_TRUE(voice.running && voice.generation == generation && lv_obj_is_visible(qr));
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_set_language(SYSTEM_UI_LANGUAGE_EN));
    TEST_ASSERT_EQUAL_STRING("Link Xiaozhi", lv_label_get_text(lv_obj_get_child(page, 4)));
    voice.pairing_code = "098765";
    advance(200);
    TEST_ASSERT_EQUAL_STRING("098765", lv_label_get_text(code));
    voice.running = false;
    voice.pairing_code = NULL;
    voice.binding_result = SYSTEM_UI_VOICE_BINDING_FAILED;
    s_ui.network.sta_connected = true;
    advance(300);
    TEST_ASSERT_FALSE(lv_obj_is_visible(guide));
    TEST_ASSERT_EQUAL_STRING("Time ran out. Get a new code to try again.", lv_label_get_text(lv_obj_get_child(empty, 2)));
    s_ui.network.sta_connected = false;
    advance(300);
    TEST_ASSERT_EQUAL_STRING("Reconnect to Wi-Fi, then get a new code.", lv_label_get_text(lv_obj_get_child(empty, 2)));
    // Retry must admit a fresh generation before showing its new code.
    uint32_t expired = voice.generation;
    voice.pairing_code = "000127";
    voice.binding_result = SYSTEM_UI_VOICE_CONNECTING;
    send_pointer(indev, 240, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 240, 440, LV_INDEV_STATE_RELEASED);
    advance(300);
    TEST_ASSERT_TRUE(voice.generation != expired && voice.running);
    guide = lv_obj_get_child(page, -1);
    code = lv_obj_get_child(lv_obj_get_child(guide, 1), 1);
    TEST_ASSERT_EQUAL_STRING("000127", lv_label_get_text(code));
    voice.pairing_code = NULL;
    voice.running = false;
    voice.binding_result = SYSTEM_UI_VOICE_BOUND;
    advance(300);
    TEST_ASSERT_TRUE(lv_obj_is_visible(empty) && !voice.running);
    TEST_ASSERT_EQUAL_STRING("Device linked", lv_label_get_text(lv_obj_get_child(empty, 1)));
    voice.binding_result = SYSTEM_UI_VOICE_CONNECTING;
    send_pointer(indev, 240, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 240, 440, LV_INDEV_STATE_RELEASED);
    advance(300);
    TEST_ASSERT_TRUE(voice.running && !lv_obj_is_visible(empty));
    voice.running = false; // Cloud goodbye
    advance(6000);
    TEST_ASSERT_TRUE(s_ui.voice_panel && s_modal && !voice.ended);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(!s_ui.voice_panel && !s_modal && !voice.ended);

    unsigned clicks = 0;
    lv_obj_t *app = lv_obj_create(NULL);
    lv_obj_add_flag(app, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(app, count_click, LV_EVENT_CLICKED, &clicks);
    lv_screen_load(app);
    s_display_exclusive = true;
    s_raw_active = true;
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(true) == ESP_ERR_INVALID_STATE && !voice.running);
    s_raw_active = false;
    display_service_touch_snapshot_t touch = {.count = 1, .points = {{.x = 240, .y = 2}}};
    TEST_ASSERT_TRUE(system_ui_voice_filter_touch(&touch, &s_ui.voice_swipe));
    touch.points[0].y = 150;
    TEST_ASSERT_TRUE(system_ui_voice_filter_touch(&touch, &s_ui.voice_swipe));
    TEST_ASSERT_TRUE(system_ui_voice_filter_touch(&touch, &s_ui.voice_swipe) && s_voice_gestures == 1);
    touch.count = 0;
    TEST_ASSERT_TRUE(system_ui_voice_filter_touch(&touch, &s_ui.voice_swipe));
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(false) == ESP_OK);
    advance(200);
    TEST_ASSERT_TRUE(s_modal && voice.running && lv_screen_active() == app);
    send_pointer(indev, 6, 240, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 6, 240, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(clicks == 0 && s_modal);
    voice.busy = true;
    send_pointer(indev, 240, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 240, 440, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(s_modal && voice.running);
    voice.busy = false;
    advance(200);
    TEST_ASSERT_TRUE(s_modal && !voice.running && voice.ended == 1);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(!s_modal && voice.ended == 1 && clicks == 0 && lv_screen_active() == app);
    send_pointer(indev, 240, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 240, 440, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(clicks == 1);

    TEST_ASSERT_TRUE(system_ui_voice_show_locked(true) == ESP_OK);
    advance(200);
    ++voice.generation; // A delayed End must not stop a replacement.
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(true) == ESP_OK);
    advance(200);
    TEST_ASSERT_TRUE(!s_modal && voice.running && voice.ended == 1);
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(true) == ESP_OK);
    advance(200);
    s_raw_active = true;
    system_ui_voice_scene_changed_locked(true); // Implicit close of a shared session.
    TEST_ASSERT_TRUE(!s_modal && voice.running && voice.ended == 1);
    s_raw_active = false;
    voice.running = false;
    voice.disabled = true;
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(true) == ESP_OK);
    advance(200);
    TEST_ASSERT_TRUE(s_modal && !voice.running);
    advance(6000);
    TEST_ASSERT_TRUE(!s_modal && lv_screen_active() == app);
    voice.disabled = false;
    voice.pairing_code = "012345";
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_voice_show_locked(false));
    advance(200);
    unsigned ended = voice.ended;
    send_pointer(indev, 240, 440, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 240, 440, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(!s_modal && !voice.running && voice.ended == ended + 1);
    voice.pairing_code = NULL;
    test_history(indev, &voice);
    s_ui.font = NULL;
    // External sessions are displayed by generation, including when the
    // previous transcript is still open. A late event cannot toggle voice.
    uint32_t previous = voice.generation;
    TEST_ASSERT_TRUE(system_ui_voice_attach_locked(previous) == ESP_OK);
    advance(200);
    voice.running = false;
    advance(300);
    voice.running = true;
    ++voice.generation;
    TEST_ASSERT_TRUE(system_ui_voice_attach_locked(voice.generation) == ESP_OK);
    TEST_ASSERT_TRUE(system_ui_voice_attach_locked(previous) == ESP_OK);
    TEST_ASSERT_TRUE(system_ui_voice_attach_locked(voice.generation) == ESP_OK);
    advance(200);
    TEST_ASSERT_TRUE(s_modal && voice.running && voice.generation == previous + 1);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 42, 36, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(!s_modal && voice.running);
    voice.running = false;
    TEST_ASSERT_TRUE(system_ui_voice_attach_locked(previous) == ESP_OK);
    advance(200);
    TEST_ASSERT_TRUE(!s_modal && !voice.running && voice.generation == previous + 1);
    TEST_ASSERT_TRUE(lv_screen_active() == app);
    TEST_ASSERT_TRUE(system_ui_voice_show_locked(false) == ESP_OK);
    advance(200);
    TEST_ASSERT_TRUE(s_modal && voice.running);
    TEST_ASSERT_TRUE(system_ui_dismiss_voice(previous) == ESP_OK && s_modal);
    TEST_ASSERT_TRUE(system_ui_dismiss_voice(voice.generation) == ESP_OK && !s_modal && voice.running);
    unsigned before_click = clicks;
    send_pointer(indev, 6, 240, LV_INDEV_STATE_PRESSED);
    send_pointer(indev, 6, 240, LV_INDEV_STATE_RELEASED);
    TEST_ASSERT_TRUE(clicks == before_click + 1);
    lv_indev_delete(indev);
    s_display_exclusive = false;
    lv_screen_load(s_ui.home_screen);
    lv_obj_delete(app);
    s_ui.voice = (system_ui_voice_config_t) {
        0
    };
}

void claw_test_case_setup(void)
{
    memset(&s_ui, 0, sizeof(s_ui));
    memset(&s_agent, 0, sizeof(s_agent));
    s_now_ms = 0;
    s_random_number = 0;
    s_activity_reads = 0;
    s_framebuffer_oom = false;
    s_native_buffer_only = false;
    s_display_exclusive = false;
    s_raw_active = false;
    s_modal = false;
    s_voice_gestures = 0;
    s_snapshot_busy = false;
    s_track_refresh = false;
    s_home_test_active = true;
}

void claw_test_case_teardown(void)
{
    s_framebuffer_oom = false;
    s_display_exclusive = false;
    s_home_test_active = false;
}

TEST_CASE("lobster playback and character render bounds stay in surface", "[system_ui]")
{
    lobster_playback_t playback = {0};
    system_ui_agent_activity_t activity = {.phase = SYSTEM_UI_AGENT_IDLE};
    s_random_number = 25;
    lobster_playback_update(&playback, &activity, 0, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_IDLE, playback.pose);
    TEST_ASSERT_EQUAL_INT64(45000000, playback.hello_at_us);
    lobster_playback_update(&playback, &activity, 44999999, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_IDLE, playback.pose);
    lobster_playback_update(&playback, &activity, 45000000, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_HELLO, playback.pose);
    s_random_number = 0;
    lobster_playback_update(&playback, &activity, 46900000, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_IDLE, playback.pose);
    TEST_ASSERT_EQUAL_INT64(66900000, playback.hello_at_us);
    lobster_playback_update(&playback, &activity, 66900000, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_HELLO, playback.pose);
    activity.phase = SYSTEM_UI_AGENT_WORKING;
    lobster_playback_update(&playback, &activity, 66950000, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_WORK, playback.pose);
    TEST_ASSERT_EQUAL_INT64(0, playback.hello_at_us);

    activity.phase = SYSTEM_UI_AGENT_IDLE;
    activity.last_result = SYSTEM_UI_AGENT_RESULT_SUCCEEDED;
    activity.completed_at_us = 67100000;
    activity.completion_seq = 1;
    lobster_playback_update(&playback, &activity, 67100000, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_HAPPY, playback.pose);
    lobster_playback_update(&playback, &activity, 68100000, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_HAPPY, playback.pose);
    TEST_ASSERT_EQUAL_INT64(67100000, playback.started_at_us);
    activity.phase = SYSTEM_UI_AGENT_WORKING;
    activity.last_result = SYSTEM_UI_AGENT_RESULT_NONE;
    lobster_playback_update(&playback, &activity, 68150000, __wrap_esp_random);
    TEST_ASSERT_EQUAL(LOBSTER_WORK, playback.pose);
    TEST_ASSERT_EQUAL_INT64(0, playback.effect_until_us);

    lobster_scene_t *scene = lobster_scene_create();
    uint16_t *pixels = malloc(LOBSTER_SURFACE_PIXELS * sizeof(*pixels));
    TEST_ASSERT_NOT_NULL(scene);
    TEST_ASSERT_NOT_NULL(pixels);
    TEST_ASSERT_FALSE(lobster_scene_render(scene, pixels, LOBSTER_SURFACE_PIXELS - 1, LOBSTER_IDLE, 0));
    uint16_t background = 0;
#if CONFIG_SYSTEM_UI_THEME_CHRISTMAS
    background = lv_color_to_u16(system_ui_color(SYSTEM_UI_COLOR_BG));
#endif
    for (unsigned pose = 0; pose < LOBSTER_POSE_COUNT; ++pose) {
        for (unsigned frame = 0; frame < 200; ++frame) {
            TEST_ASSERT_TRUE(lobster_scene_render(scene, pixels, LOBSTER_SURFACE_PIXELS, pose, frame / 20.0f));
            for (unsigned x = 0; x < LOBSTER_SURFACE_WIDTH; ++x) {
                TEST_ASSERT_EQUAL_UINT16(background, pixels[x]);
                TEST_ASSERT_EQUAL_UINT16(background, pixels[LOBSTER_SURFACE_PIXELS - LOBSTER_SURFACE_WIDTH + x]);
            }
            for (unsigned y = 0; y < LOBSTER_SURFACE_HEIGHT; ++y) {
                TEST_ASSERT_EQUAL_UINT16(background, pixels[y * LOBSTER_SURFACE_WIDTH]);
                TEST_ASSERT_EQUAL_UINT16(background, pixels[(y + 1) * LOBSTER_SURFACE_WIDTH - 1]);
            }
        }
    }
    lobster_scene_destroy(scene);
    free(pixels);
    pixels = NULL;
}

static void check_swipe_damage(lv_display_t *display)
{
    lv_obj_t *tile = s_ui.launcher_first_tile;
    // Include a partially occupied second row and exercise both screen edges.
    for (int i = 0; i < 4; ++i) {
        lv_obj_t *card = lv_obj_create(tile);
        TEST_ASSERT_NOT_NULL(card);
        lv_obj_remove_style_all(card);
        lv_obj_add_flag(card, SYSTEM_UI_FLAG_HIT_TARGET);
        lv_obj_set_size(card, 134, 106);
        lv_obj_t *icon = lv_obj_create(card);
        TEST_ASSERT_NOT_NULL(icon);
        lv_obj_set_size(icon, 72, 72);
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_set_pos(card, 24 + i % 3 * 148, 70 + i / 3 * 120);
        lv_obj_t *name = lv_label_create(card);
        TEST_ASSERT_NOT_NULL(name);
        lv_label_set_text_fmt(name, "App %d", i);
        lv_obj_align(name, LV_ALIGN_BOTTOM_MID, 0, 0);
    }
    lv_obj_update_layout(tile);
    const int32_t step_px = 32;
    const int32_t steps = (int32_t)s_ui.width / step_px;
    for (int step = 0; step < 2 * steps; ++step) {
        unsigned flushed = check_damage(display, 0, step < steps ? -step_px : step_px);
        TEST_ASSERT_LESS_THAN(s_ui.width * s_ui.height, flushed);
        if (step + 1 == steps) {
            TEST_ASSERT_EQUAL_PTR(tile, lv_tileview_get_tile_active(s_ui.tileview));
        }
    }
    TEST_ASSERT_EQUAL_PTR(s_ui.home_tile, lv_tileview_get_tile_active(s_ui.tileview));

    // Rapid direction changes must include both edges, including one-pixel
    // moves and jumps where the old and new positions no longer overlap.
    const int32_t shifts[] = {-1, -5, -86, 20, -178, 18, -90, -158, 305, -11, 50, 136};
    for (size_t i = 0; i < sizeof(shifts) / sizeof(shifts[0]); ++i) {
        check_damage(display, 0, shifts[i]);
    }
    TEST_ASSERT_EQUAL_PTR(s_ui.home_tile, lv_tileview_get_tile_active(s_ui.tileview));

    // A later full repaint must not be narrowed to the last scroll.
    memset(s_refreshed_pixels, 0, sizeof(s_refreshed_pixels));
    s_track_refresh = true;
    lv_obj_invalidate(s_ui.home_screen);
    lv_refr_now(display);
    s_track_refresh = false;
    TEST_ASSERT_TRUE(s_refreshed_pixels[0][0] && s_refreshed_pixels[s_ui.height - 1][s_ui.width - 1]);
}

TEST_CASE("home layouts, composed poses, QR toggle, launcher swipe, display ownership and clock fallback", "[system_ui]")
{
    lv_init();
    lv_display_t *display = lv_display_create(480, 480);
    TEST_ASSERT_NOT_NULL(display);
    lv_display_set_buffers(display, s_display_buffer, NULL, sizeof(s_display_buffer), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, refresh_done);
    s_ui = (system_ui_state_t) {
        .width = 480, .height = 480, .started = true, .get_agent_activity = read_agent
    };
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_create_home_locked(false));
    TEST_ASSERT_NOT_NULL(s_ui.home_lobster);
    TEST_ASSERT_EQUAL(LV_SCALE_NONE, lv_image_get_scale(lv_obj_get_child(s_ui.home_tile, 0)));
    lv_obj_t *caption = lv_obj_get_child(s_ui.home_tile, 1);
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Getting ready…" : "Agent not ready", lv_label_get_text(caption));
    lv_refr_now(display);
    memset(s_refreshed_pixels, 0, sizeof(s_refreshed_pixels));
    s_track_refresh = true;
    advance(300);
    lv_refr_now(display);
    s_track_refresh = false;
    TEST_ASSERT_FALSE(s_refreshed_pixels[240][240]);
    s_agent.phase = SYSTEM_UI_AGENT_IDLE;
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Waiting for Wi-Fi" : "Agent idle", lv_label_get_text(caption));
    s_ui.network = (system_ui_network_snapshot_t) {
        .sta_connected = true, .sta_ssid = "Office", .sta_ip = "192.168.1.42",
    };
    system_ui_home_update_locked();
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Claw is ready" : "Agent idle", lv_label_get_text(caption));
    check_composition();
    check_motion_damage(display, 150);
    advance(20000);
    advance(650);
    check_composition();

    s_agent.phase = SYSTEM_UI_AGENT_WORKING;
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Working on it" : "Agent working", lv_label_get_text(caption));
    s_agent.active_subagents = 1;
    advance(50);
    TEST_ASSERT_EQUAL_STRING("Working (1 subagent)", lv_label_get_text(caption));
    s_agent.active_subagents = 2;
    advance(50);
    TEST_ASSERT_EQUAL_STRING("Working (2 subagents)", lv_label_get_text(caption));
    s_agent.active_subagents = 0;
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Working on it" : "Agent working", lv_label_get_text(caption));
    advance(200);
    check_composition();
    s_snapshot_busy = true;
    s_agent.phase = SYSTEM_UI_AGENT_WAITING;
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Working on it" : "Agent working", lv_label_get_text(caption));
    s_snapshot_busy = false;
    s_agent.active_subagents = 1;
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Your call" : "Approval needed", lv_label_get_text(caption));
    s_agent.active_subagents = 0;
    s_agent.phase = SYSTEM_UI_AGENT_WORKING;
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Working on it" : "Agent working", lv_label_get_text(caption));
    finish(SYSTEM_UI_AGENT_RESULT_SUCCEEDED);
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "All done!" : "Agent finished", lv_label_get_text(caption));
    check_motion_damage(display, 650);
    check_composition();
    advance(1100);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Claw is ready" : "Agent idle", lv_label_get_text(caption));
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Claw is ready" : "Agent idle", lv_label_get_text(caption));
    finish(SYSTEM_UI_AGENT_RESULT_FAILED);
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Couldn't do it" : "Agent failed", lv_label_get_text(caption));
    finish(SYSTEM_UI_AGENT_RESULT_CANCELLED);
    advance(50);
    TEST_ASSERT_EQUAL_STRING("Agent cancelled", lv_label_get_text(caption));

    lv_tileview_set_tile(s_ui.tileview, s_ui.launcher_first_tile, LV_ANIM_OFF);
    unsigned reads = s_activity_reads;
    finish(SYSTEM_UI_AGENT_RESULT_SUCCEEDED);
    advance(1000);
    TEST_ASSERT_EQUAL_UINT(reads, s_activity_reads);
    lv_tileview_set_tile(s_ui.tileview, s_ui.home_tile, LV_ANIM_OFF);
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Claw is ready" : "Agent idle", lv_label_get_text(caption));
    check_motion_damage(display, 150);
    s_display_exclusive = true;
    system_ui_home_lobster_sync_locked();
    reads = s_activity_reads;
    advance(50);
    TEST_ASSERT_EQUAL_UINT(reads, s_activity_reads);
    s_display_exclusive = false;
    system_ui_home_lobster_sync_locked();
    advance(50);
    TEST_ASSERT_GREATER_THAN(reads, s_activity_reads);

    // The smaller buffer must still animate with the LVGL scale transform.
    s_native_buffer_only = true;
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_reload_home());
    TEST_ASSERT_NOT_NULL(s_ui.home_lobster);
    TEST_ASSERT_GREATER_THAN(LV_SCALE_NONE, lv_image_get_scale(lv_obj_get_child(s_ui.home_tile, 0)));
    advance(50);
    check_composition();
    check_motion_damage(display, 150);
    check_swipe_damage(display);
    s_native_buffer_only = false;
    s_framebuffer_oom = true;
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_reload_home());
    TEST_ASSERT_NULL(s_ui.home_lobster);
    TEST_ASSERT_GREATER_THAN(100, lv_obj_get_height(s_ui.time_label));
    s_framebuffer_oom = false;
    TEST_ASSERT_EQUAL(ESP_OK, system_ui_reload_home());
    TEST_ASSERT_NOT_NULL(s_ui.home_lobster);
    advance(50);
    TEST_ASSERT_EQUAL_STRING(system_ui_wish_mode() ? "Claw is ready" : "Agent idle", lv_label_get_text(lv_obj_get_child(s_ui.home_tile, 1)));
    check_swipe_damage(display);
    test_network_view(display);
    test_voice_panel(display);
    // An interrupted gesture or teardown must restore shared timers.
    lv_timer_t *refresh = lv_display_get_refr_timer(display);
    lv_timer_t *animation = lv_anim_get_timer();
    uint32_t refresh_ms = refresh->period, animation_ms = animation->period;
    lv_tileview_set_tile(s_ui.tileview, s_ui.launcher_first_tile, LV_ANIM_ON);
    TEST_ASSERT_LESS_THAN_UINT32(refresh_ms, refresh->period);
    lv_obj_stop_scroll_anim(s_ui.tileview);
    lv_refr_now(display);
    TEST_ASSERT_EQUAL_UINT32(refresh_ms, refresh->period);
    TEST_ASSERT_EQUAL_UINT32(animation_ms, animation->period);
    lv_tileview_set_tile(s_ui.tileview, s_ui.launcher_first_tile, LV_ANIM_ON);
    TEST_ASSERT_LESS_THAN_UINT32(refresh_ms, refresh->period);
    system_ui_delete_home_locked();
    TEST_ASSERT_EQUAL_UINT32(refresh_ms, refresh->period);
    TEST_ASSERT_EQUAL_UINT32(animation_ms, animation->period);
    lv_display_delete(display);

    test_home_layout(480, 480, true);
    test_home_layout(320, 240, true);
    test_home_layout(240, 240, true);
    test_home_layout(284, 240, true);
    test_home_layout(240, 284, true);
    test_home_layout(360, 360, true);
    test_home_layout(800, 480, true);
    test_home_layout(1024, 600, true);
    test_home_layout(135, 240, false);
    lv_deinit();
}
