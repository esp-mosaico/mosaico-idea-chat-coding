// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "claw_test_lua.h"
#include "claw_test_runner.h"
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
static uint8_t *s_font;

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
    if (s_desktop) {
        TEST_ASSERT_EQUAL(ESP_OK, display_service_lock());
        display_service_release_font_locked(s_font);
        s_font = NULL;
        size_t size;
        const uint8_t *remaining = display_service_acquire_font_locked(FONT_PATH, &size);
        display_service_release_font_locked(remaining);
        display_service_unlock();
        TEST_ASSERT_EQUAL(ESP_OK, display_service_close(s_desktop));
        s_desktop = NULL;
        TEST_ASSERT_NULL(remaining);
    }
}

TEST_CASE("education hub handles discovery, selection and stale snapshots", "[education]")
{
    install_font_file();
    claw_test_lua_expect_file("education.lua", "{\"group\":\"hub\"}", CLAW_LUA_JOB_DONE, "passed");
}

TEST_CASE("education Apps drive hardware contracts and release on detach", "[education]")
{
    // Only the desktop holds the font. Reopening its file on any handoff must fail.
    const display_service_session_config_t config = {
        .owner_name = "desktop", .mode = DISPLAY_SERVICE_MODE_SHARED_LVGL,
    };
    TEST_ASSERT_EQUAL(ESP_OK, display_service_open(&config, &s_desktop));
    size_t size = NotoSansSC_Regular_sub_ttf_end - NotoSansSC_Regular_sub_ttf_start;
    TEST_ASSERT_EQUAL(ESP_OK, display_service_lock());
    display_service_set_default_screen_locked(lv_screen_active());
    uint8_t *bytes = malloc(size);
    if (bytes) {
        memcpy(bytes, NotoSansSC_Regular_sub_ttf_start, size);
        if (display_service_share_font_locked(FONT_PATH, bytes, size)) {
            s_font = bytes;
        } else {
            free(bytes);
        }
    }
    display_service_unlock();
    TEST_ASSERT_NOT_NULL(s_font);
    claw_test_lua_expect_file("education.lua", "{\"group\":\"devices\"}", CLAW_LUA_JOB_DONE, "passed");
}
