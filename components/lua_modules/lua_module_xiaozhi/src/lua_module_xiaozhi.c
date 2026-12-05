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
    lua_pushinteger(L, snap.lua_calls); lua_setfield(L, -2, "lua_calls");
    return 1;
}

static const char *string_at(lua_State *L, int index)
{
    size_t n;
    luaL_checktype(L, index, LUA_TSTRING);
    const char *value = lua_tolstring(L, index, &n);
    luaL_argcheck(L, n && n == strlen(value), 1, "expected a nonempty string");
    return value;
}

static const char *string_field(lua_State *L, int index, const char *key)
{
    lua_getfield(L, index, key);
    return string_at(L, -1);
}

static bool flag(lua_State *L, int index, const char *key)
{
    lua_getfield(L, index, key);
    luaL_argcheck(L, lua_isnil(L, -1) || lua_isboolean(L, -1), 1, "expected a boolean");
    bool value = lua_toboolean(L, -1);
    lua_pop(L, 1);
    return value;
}

// Stage declarations in VM-owned memory before acquiring a service lease.
static xz_parameters_t *parameters(lua_State *L)
{
    bool async = flag(L, 1, "async");
    lua_getfield(L, 1, "parameters");
    if (lua_isnil(L, -1) && !async) {
        return NULL;
    }
    int table = lua_gettop(L);
    xz_parameters_t *params = lua_newuserdatauv(L, sizeof(*params), 0);
    memset(params, 0, sizeof(*params));
    params->async = async;
    if (lua_isnil(L, table)) {
        return params;
    }
    luaL_checktype(L, table, LUA_TTABLE);
    lua_pushnil(L);
    while (lua_next(L, table)) {
        luaL_argcheck(L, params->count < XZ_PARAM_LIMIT, 1, "too many script parameters");
        xz_parameter_t *p = &params->fields[params->count++];
        int spec = lua_gettop(L);
        luaL_checktype(L, spec, LUA_TTABLE);
        const char *name = string_at(L, spec - 1);
        const char *type = string_field(L, spec, "type");
        const char *desc = string_field(L, spec, "description");
        p->required = flag(L, spec, "required");
        luaL_argcheck(L, strlcpy(p->name, name, sizeof(p->name)) < sizeof(p->name) &&
                      strlcpy(p->type, type, sizeof(p->type)) < sizeof(p->type) &&
                      strlcpy(p->description, desc, sizeof(p->description)) < sizeof(p->description),
                      1, "script parameter declaration too long");
        lua_settop(L, spec - 1);
    }
    return params;
}

static int register_script(lua_State *L)
{
    const claw_execution_context_t *ctx = claw_lua_runtime_context(L);
    if (!ctx || (ctx->source != CLAW_EXECUTION_CONSOLE && ctx->source != CLAW_EXECUTION_ROUTER && ctx->source != CLAW_EXECUTION_SERVICE)) {
        return claw_lua_module_error(L, "not_allowed", "Device tool registration requires a local configuration script");
    }
    luaL_checktype(L, 1, LUA_TTABLE);
    const char *name = string_field(L, 1, "name");
    const char *description = string_field(L, 1, "description");
    const char *path = string_field(L, 1, "path");
    lua_getfield(L, 1, "timeout_ms");
    lua_Integer timeout = luaL_optinteger(L, -1, XZ_TOOL_TIMEOUT_MS);
    luaL_argcheck(L, timeout > 0 && timeout <= XZ_TOOL_MAX_TIMEOUT_MS, 1, "invalid timeout_ms");
    const xz_parameters_t *params = parameters(L);
    if (!claw_lua_runtime_path_access(L, path, false, false)) {
        return claw_lua_module_error(L, "invalid_path", "Script must be readable under a configured script root");
    }
    claw_service_ref_handle_t ref = claw_lua_module_context(L, "xiaozhi");
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(ref);
    if (!s) {
        return claw_lua_module_error(L, "unavailable", "Xiaozhi voice is disabled");
    }
    esp_err_t err = xz_script_register(s, name, description, path, (uint32_t)timeout, params);
    claw_service_ref_release(ref);
    return result(L, err);
}

static int open_module(lua_State *L)
{
    static const luaL_Reg methods[] = {{"start_conversation", start_conversation}, {"end_conversation", end_conversation},
        {"status", status}, {"register_script", register_script}, {"open_chat", xz_open_chat}, {NULL, NULL}
    };
    luaL_newlib(L, methods);
    return 1;
}

static esp_err_t install(claw_lua_runtime_handle_t lua, void *ref)
{
    return claw_lua_runtime_register_module(lua, "xiaozhi", open_module, ref, NULL);
}

const claw_lua_module_desc_t lua_module_xiaozhi_desc = {.id = "xiaozhi", .install = install};
