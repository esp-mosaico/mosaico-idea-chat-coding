/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "claw_test_lua.h"
#include "claw_test_runner.h"
#include "claw_utils_font.h"
#include "display_service.h"
#include "lua_image.h"
#include "lua_module_display.h"
#include "lua_module_lvgl.h"
#include "unity.h"

CLAW_TEST_LUA_EMBEDDED(education_lua);
CLAW_TEST_LUA_EMBEDDED(mosaico_christmas_lua);
CLAW_TEST_LUA_EMBEDDED(NotoSansSC_Regular_sub_ttf);

#define FONT_PATH "fonts/NotoSansSC-Regular-sub.ttf"

static display_service_session_handle_t s_desktop;
static claw_utils_font_t s_font;

static esp_err_t install(claw_lua_runtime_handle_t runtime, void *ctx)
{
    esp_err_t err = lua_module_lvgl_register(runtime, claw_test_runner_root());
    if (err == ESP_OK) {
        err = lua_module_image_register(runtime);
    }
    return err == ESP_OK ? lua_module_display_register(runtime) : err;
}

static void install_font_file(void)
{
    char path[112];
    const char *root = claw_test_runner_root();
    snprintf(path, sizeof(path), "%s/fonts", root);
    TEST_ASSERT_EQUAL(0, mkdir(path, 0700));
    snprintf(path, sizeof(path), "%s/" FONT_PATH, root);
    FILE *font = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(font);
    size_t length = NotoSansSC_Regular_sub_ttf_end - NotoSansSC_Regular_sub_ttf_start;
    size_t written = fwrite(NotoSansSC_Regular_sub_ttf_start, 1, length, font);
    TEST_ASSERT_EQUAL(0, fclose(font));
    TEST_ASSERT_EQUAL(length, written);
}

void claw_test_case_setup(void)
{
    static const claw_test_lua_script_t scripts[] = {
        CLAW_TEST_LUA_SCRIPT("education.lua", education_lua),
        CLAW_TEST_LUA_SCRIPT("mosaico_christmas.lua", mosaico_christmas_lua),
    };
    const claw_test_lua_config_t config = {
        .scripts = scripts, .script_count = sizeof(scripts) / sizeof(scripts[0]), .install = install,
        .job_timeout_ms = 20000, .task_stack_bytes = 24576,
    };
    claw_test_lua_begin(&config);
}

void claw_test_case_teardown(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, claw_test_lua_end());
    if (s_font.bytes) {
        claw_utils_font_release(&s_font);
        claw_utils_font_t remaining = {0};
        TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, claw_utils_font_acquire(FONT_PATH, CLAW_FONT_SYSTEM_FIRST, &remaining));
    }
    if (s_desktop) {
        TEST_ASSERT_EQUAL(ESP_OK, display_service_close(s_desktop));
        s_desktop = NULL;
    }
}

TEST_CASE("education hub handles discovery, selection and stale snapshots", "[education]")
{
    install_font_file();
    claw_test_lua_expect_file("education.lua", "{\"group\":\"hub\"}", CLAW_LUA_JOB_DONE, "passed");
}

TEST_CASE("education Apps drive hardware contracts and release on detach", "[education]")
{
    // Only the shared font cache holds the font after unlinking; reopening the file must fail.
    const display_service_session_config_t config = {
        .owner_name = "desktop", .mode = DISPLAY_SERVICE_MODE_SHARED_LVGL,
    };
    TEST_ASSERT_EQUAL(ESP_OK, display_service_open(&config, &s_desktop));
    TEST_ASSERT_EQUAL(ESP_OK, display_service_lock());
    display_service_set_default_screen_locked(lv_screen_active());
    display_service_unlock();
    install_font_file();
    TEST_ASSERT_EQUAL(ESP_OK, claw_utils_font_acquire(FONT_PATH, CLAW_FONT_SYSTEM_FIRST, &s_font));
    char path[112];
    snprintf(path, sizeof(path), "%s/" FONT_PATH, claw_test_runner_root());
    TEST_ASSERT_EQUAL(0, unlink(path));
    claw_test_lua_expect_file("education.lua", "{\"group\":\"devices\"}", CLAW_LUA_JOB_DONE, "passed");
}
