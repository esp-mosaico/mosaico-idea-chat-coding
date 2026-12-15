/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lua_module_xiaozhi.h"
#include "xiaozhi_internal.h"
#include <string.h>
#include "claw_lua_module.h"
#include "lauxlib.h"

static int result(lua_State *L, esp_err_t err)
{
    if (err != ESP_OK) {
        return claw_lua_module_error(L, err == ESP_ERR_INVALID_STATE ? "unavailable" : "xiaozhi_failed", esp_err_to_name(err));
    }
    lua_pushboolean(L, true);
    return 1;
}

static int change(lua_State *L, bool start)
{
    claw_service_ref_handle_t ref = claw_lua_module_context(L, "xiaozhi");
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(ref);
    if (!s) {
        return claw_lua_module_error(L, "unavailable", "Xiaozhi voice is disabled");
    }
    esp_err_t err = start ? claw_xiaozhi_start_conversation(s) : claw_xiaozhi_end_conversation(s);
    claw_service_ref_release(ref);
    return result(L, err);
}

static int start_conversation(lua_State *L)
{
    return change(L, true);
}

static int end_conversation(lua_State *L)
{
    return change(L, false);
}

static int status(lua_State *L)
{
    claw_service_ref_handle_t ref = claw_lua_module_context(L, "xiaozhi");
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(ref);
    claw_xiaozhi_status_t snap = {.state = "disabled"};
    if (s) {
        esp_err_t err = claw_xiaozhi_status(s, &snap);
        claw_service_ref_release(ref);
        if (err != ESP_OK) {
            return result(L, err);
        }
    }
    lua_createtable(L, 0, 13);
    lua_pushstring(L, snap.state); lua_setfield(L, -2, "state");
    if (!strcmp(snap.state, "pairing")) {
        lua_pushstring(L, snap.activation_code); lua_setfield(L, -2, "activation_code");
        lua_pushstring(L, snap.activation_url); lua_setfield(L, -2, "activation_url");
        lua_pushstring(L, snap.activation_hint); lua_setfield(L, -2, "activation_hint");
    }
    lua_pushboolean(L, snap.binding_session && !strcmp(snap.state, "ready")); lua_setfield(L, -2, "binding_complete");
    lua_pushboolean(L, snap.mqtt_connected); lua_setfield(L, -2, "mqtt_connected");
#if CONFIG_APP_XIAOZHI_WAKE_WORD
    lua_pushboolean(L, snap.wake_active); lua_setfield(L, -2, "wake_active");
    if (snap.wake_error != ESP_OK) {
        lua_pushstring(L, esp_err_to_name(snap.wake_error)); lua_setfield(L, -2, "wake_error");
    }
#endif
    lua_pushstring(L, esp_err_to_name(snap.error)); lua_setfield(L, -2, "error");
    if (snap.transport_error[0]) {
        lua_pushstring(L, snap.transport_error); lua_setfield(L, -2, "transport_error");
    }
    lua_pushinteger(L, snap.generation); lua_setfield(L, -2, "generation");
    lua_pushinteger(L, snap.sent_frames); lua_setfield(L, -2, "sent_frames");
    lua_pushinteger(L, snap.played_frames); lua_setfield(L, -2, "played_frames");
    lua_pushinteger(L, snap.agent_calls); lua_setfield(L, -2, "agent_calls");
    lua_pushinteger(L, snap.agent_hint_id); lua_setfield(L, -2, "agent_hint_id");
    lua_pushboolean(L, snap.agent_hint_read); lua_setfield(L, -2, "agent_hint_read");
    if (snap.last_opened_app[0]) {
        lua_pushstring(L, snap.last_opened_app); lua_setfield(L, -2, "last_opened_app");
    }
    return 1;
}

static int open_module(lua_State *L)
{
    static const luaL_Reg methods[] = {{"start_conversation", start_conversation}, {"end_conversation", end_conversation},
        {"status", status}, {"open_chat", xz_open_chat}, {NULL, NULL}
    };
    luaL_newlib(L, methods);
    return 1;
}

static esp_err_t install(claw_lua_runtime_handle_t lua, void *ref)
{
    return claw_lua_runtime_register_module(lua, "xiaozhi", open_module, ref, NULL);
}

const claw_lua_module_desc_t lua_module_xiaozhi_desc = {.id = "xiaozhi", .install = install};
