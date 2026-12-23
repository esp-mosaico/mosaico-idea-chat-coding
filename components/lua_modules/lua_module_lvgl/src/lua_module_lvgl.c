/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lua_lvgl_private.h"
#include "claw_paths.h"

esp_err_t lua_module_lvgl_capture(claw_lua_runtime_handle_t runtime, const char *job_id,
                                  uint16_t *pixels, uint16_t width, uint16_t height)
{
#if LV_USE_SNAPSHOT
    lua_lvgl_state_t *lv = claw_lua_runtime_module_instance(runtime, luaopen_lvgl);
    if (!lv || !job_id || !pixels || !width || !height || width > UINT32_MAX / sizeof(*pixels) / height) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t stride = width * sizeof(*pixels);
    lv_draw_buf_t draw;
    if (lv_draw_buf_init(&draw, width, height, LV_COLOR_FORMAT_RGB565, stride, pixels, stride * height) != LV_RESULT_OK) {
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t err = lua_lvgl_state_lock(lv);
    if (err != ESP_OK) {
        return err;
    }
    err = ESP_ERR_INVALID_STATE;
    if (lv->exclusive_locked && lv->runtime_initialized && lv->display && !strcmp(job_id, lv->job_id) &&
            lv->width == width && lv->height == height && display_service_session_is_valid(lv->display_session)) {
        lv_obj_t *screen = lv_display_get_screen_active(lv->display);
        if (screen && lv_snapshot_take_to_draw_buf(screen, LV_COLOR_FORMAT_RGB565, &draw) == LV_RESULT_OK) {
            err = ESP_OK;
        }
    }
    lua_lvgl_state_unlock(lv);
    return err;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static void lua_lvgl_register_funcs(lua_State *L, const luaL_Reg *funcs)
{
    for (; funcs && funcs->name; funcs++) {
        lua_pushcfunction(L, funcs->func);
        lua_setfield(L, -2, funcs->name);
    }
}

int luaopen_lvgl(lua_State *L)
{
    /* Fail at require time rather than on the first call when lvgl is not registered. */
    (void)lua_lvgl_state(L);
    /* Build all per-type metatables ("lvgl.obj.<type>") with their
     * inherited base methods. After this, lua_lvgl_push_obj() can find
     * the right metatable for any widget type via lua_lvgl_metatable_for_type().
     */
    lua_lvgl_register_metatables(L);
    lua_lvgl_register_font_metatable(L);
    lua_lvgl_register_style_metatable(L);
    lua_lvgl_events_register_metatable(L);

    /* The `lvgl` module table hosts only runtime + factory entries.
     * All object operations (set_xxx / get_xxx / delete / clean / load /
     * add_text / set_cell / ...) are invoked as methods on widget userdata. */
    lua_newtable(L);

    lua_lvgl_register_funcs(L, lua_lvgl_runtime_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_core_widget_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_data_widget_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_nav_widget_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_style_module_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_eaf_module_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_event_module_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_demo_module_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_font_module_funcs);
    lua_lvgl_register_funcs(L, lua_lvgl_diagnostic_funcs);

    lua_lvgl_push_symbol_table(L);
    lua_setfield(L, -2, "SYMBOL");
    lua_pushinteger(L, LV_SIZE_CONTENT);
    lua_setfield(L, -2, "SIZE_CONTENT");

    return 1;
}

esp_err_t lua_module_lvgl_register(claw_lua_runtime_handle_t runtime, const char *data_root)
{
    lua_lvgl_state_t *lv = NULL;
    esp_err_t err = lua_lvgl_state_create(runtime, data_root, &lv);

    if (err != ESP_OK) {
        return err;
    }
    err = claw_lua_runtime_register_module(runtime, LUA_MODULE_LVGL_NAME, luaopen_lvgl, lv, lua_lvgl_state_destroy);
    if (err != ESP_OK) {
        lua_lvgl_state_destroy(lv);
        return err;
    }
    return claw_lua_runtime_register_cleanup(runtime, lua_lvgl_exit_cleanup);
}

static esp_err_t lua_module_lvgl_install(claw_lua_runtime_handle_t runtime, void *ctx)
{
    (void)ctx;
    return lua_module_lvgl_register(runtime, claw_paths_get(CLAW_PATH_DATA));
}

const claw_lua_module_desc_t lua_module_lvgl_desc = {
    .id = "lvgl", .install = lua_module_lvgl_install,
};
