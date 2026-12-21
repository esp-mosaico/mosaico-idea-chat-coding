// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>
#include <sys/stat.h>
#include "claw_test_lua.h"
#include "claw_test_runner.h"
#include "lua_image.h"
#include "lua_module_display.h"
#include "lua_module_lvgl.h"
#include "unity.h"

CLAW_TEST_LUA_EMBEDDED(education_lua);
CLAW_TEST_LUA_EMBEDDED(mosaico_christmas_lua);
CLAW_TEST_LUA_EMBEDDED(NotoSansSC_Regular_sub_ttf);

static esp_err_t install(claw_lua_runtime_handle_t runtime, void *ctx)
{
    esp_err_t err = lua_module_lvgl_register(runtime, claw_test_runner_root());
    if (err == ESP_OK) {
        err = lua_module_image_register(runtime);
    }
    return err == ESP_OK ? lua_module_display_register(runtime) : err;
}

void claw_test_case_setup(void)
{
    char path[112];
    const char *root = claw_test_runner_root();
    snprintf(path, sizeof(path), "%s/fonts", root);
    TEST_ASSERT_EQUAL(0, mkdir(path, 0700));
    snprintf(path, sizeof(path), "%s/fonts/NotoSansSC-Regular-sub.ttf", root);
    FILE *font = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(font);
    size_t length = NotoSansSC_Regular_sub_ttf_end - NotoSansSC_Regular_sub_ttf_start;
    size_t written = fwrite(NotoSansSC_Regular_sub_ttf_start, 1, length, font);
    TEST_ASSERT_EQUAL(0, fclose(font));
    TEST_ASSERT_EQUAL(length, written);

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
}

TEST_CASE("education hub handles discovery, selection and stale snapshots", "[education]")
{
    claw_test_lua_expect_file("education.lua", "{\"group\":\"hub\"}", CLAW_LUA_JOB_DONE, "passed");
}

TEST_CASE("education Apps drive hardware contracts and release on detach", "[education]")
{
    claw_test_lua_expect_file("education.lua", "{\"group\":\"devices\"}", CLAW_LUA_JOB_DONE, "passed");
}
