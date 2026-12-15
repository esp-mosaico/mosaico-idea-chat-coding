/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lua_module_xiaozhi.h"
#include "xiaozhi_internal.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "claw_lua_module.h"
#include "claw_lua_value.h"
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
    lua_pushinteger(L, snap.lua_calls); lua_setfield(L, -2, "lua_calls");
    if (snap.last_opened_app[0]) {
        lua_pushstring(L, snap.last_opened_app); lua_setfield(L, -2, "last_opened_app");
    }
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
static esp_err_t parameters(lua_State *L, xz_parameters_t **out)
{
    bool async = flag(L, 1, "async");
    lua_getfield(L, 1, "parameters");
    *out = NULL;
    if (lua_isnil(L, -1) && !async) {
        return ESP_OK;
    }
    int table = lua_gettop(L);
    xz_parameters_t *params = lua_newuserdatauv(L, sizeof(*params), 0);
    memset(params, 0, sizeof(*params));
    *out = params;
    params->async = async;
    if (lua_isnil(L, table)) {
        return ESP_OK;
    }
    luaL_checktype(L, table, LUA_TTABLE);
    lua_pushnil(L);
    while (lua_next(L, table)) {
        if (params->count >= XZ_PARAM_LIMIT) {
            return XZ_ERR_TOOL_TOO_LARGE;
        }
        xz_parameter_t *p = &params->fields[params->count++];
        int spec = lua_gettop(L);
        luaL_checktype(L, spec, LUA_TTABLE);
        const char *name = string_at(L, spec - 1);
        const char *type = string_field(L, spec, "type");
        const char *desc = string_field(L, spec, "description");
        p->required = flag(L, spec, "required");
        if (strlcpy(p->name, name, sizeof(p->name)) >= sizeof(p->name) ||
                strlcpy(p->description, desc, sizeof(p->description)) >= sizeof(p->description)) {
            return XZ_ERR_TOOL_TOO_LARGE;
        }
        luaL_argcheck(L, strlcpy(p->type, type, sizeof(p->type)) < sizeof(p->type), 1, "invalid parameter type");
        lua_settop(L, spec - 1);
    }
    return ESP_OK;
}

// The VM owns the buffer before any file is opened. Compile these same bytes without running them.
static int read_draft(lua_State *L, const char *path, size_t limit, const char **out)
{
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) {
        return claw_lua_module_error(L, "invalid_path", "Expected a readable Lua file");
    }
    if (st.st_size <= 0 || (uint64_t)st.st_size > limit || (uint64_t)st.st_size >= SIZE_MAX) {
        return claw_lua_module_error(L, "invalid_size", "Script is empty or exceeds the Lua source limit");
    }
    size_t size = (size_t)st.st_size;
    char *bytes = lua_newuserdatauv(L, size + 1, 0);
    FILE *file = fopen(path, "rb");
    bool ok = file && fread(bytes, 1, size, file) == size && fgetc(file) == EOF && !ferror(file);
    if (file && fclose(file) != 0) {
        ok = false;
    }
    if (!ok || memchr(bytes, 0, size)) {
        return claw_lua_module_error(L, "invalid_script", "Expected a complete Lua text file");
    }
    bytes[size] = 0;
    if (luaL_loadbufferx(L, bytes, size, path, "t") != LUA_OK) {
        return claw_lua_module_error(L, "invalid_script", lua_tostring(L, -1));
    }
    lua_pop(L, 1);
    *out = bytes;
    return 0;
}

static bool can_manage(lua_State *L, bool allow_model)
{
    const claw_execution_context_t *ctx = claw_lua_runtime_context(L);
    return ctx && (ctx->source == CLAW_EXECUTION_CONSOLE || ctx->source == CLAW_EXECUTION_ROUTER ||
                   ctx->source == CLAW_EXECUTION_SERVICE || (allow_model && ctx->source == CLAW_EXECUTION_MODEL));
}

static int script_error(lua_State *L, esp_err_t err)
{
    switch (err) {
    case XZ_ERR_INDEX_FULL:
        return claw_lua_module_error(L, "index_full", "Insufficient memory for the tool index");
    case XZ_ERR_TOOL_TOO_LARGE:
        return claw_lua_module_error(L, "tool_too_large", "The declaration exceeds a field, parameter count, or catalogue page limit");
    case XZ_ERR_STORAGE_FULL:
        return claw_lua_module_error(L, "storage_full", "Insufficient storage to commit the published script");
    case ESP_ERR_NOT_FOUND:
        return claw_lua_module_error(L, "not_found", "No published script with this name");
    case ESP_ERR_INVALID_ARG:
        return claw_lua_module_error(L, "invalid_declaration", "Invalid declaration or reserved tool name");
    case ESP_ERR_NO_MEM:
        return claw_lua_module_error(L, "no_memory", "Insufficient working memory");
    default:
        return result(L, err);
    }
}

// Prepare call parameters before committing. Publication itself never submits a job.
static int prepare_receipt(lua_State *L, const char *name, const char *run_tool, const xz_parameters_t *params, int *receipt)
{
    lua_getfield(L, 1, "arguments");
    int args = lua_gettop(L);
    if (!lua_isnil(L, args)) {
        lua_pushcfunction(L, claw_lua_json_encode);
        lua_pushvalue(L, args);
        if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
            return claw_lua_module_error(L, "invalid_arguments", "Expected JSON tool arguments");
        }
        cJSON *json = cJSON_Parse(lua_tostring(L, -1));
        bool ok = json && xz_parameters_accept(params, json);
        cJSON_Delete(json);
        lua_pop(L, 1);
        if (!ok) {
            return claw_lua_module_error(L, "invalid_arguments", "Arguments do not match the tool declaration");
        }
    }
    lua_createtable(L, 0, 6);
    *receipt = lua_gettop(L);
    lua_pushstring(L, name);
    lua_setfield(L, *receipt, "name");
    lua_pushliteral(L, "published");
    lua_setfield(L, *receipt, "status");
    lua_newtable(L);
    for (size_t i = 0; params && i < params->count; ++i) {
        const xz_parameter_t *field = &params->fields[i];
        lua_createtable(L, 0, 3);
        lua_pushstring(L, field->type);
        lua_setfield(L, -2, "type");
        lua_pushstring(L, field->description);
        lua_setfield(L, -2, "description");
        lua_pushboolean(L, field->required);
        lua_setfield(L, -2, "required");
        lua_setfield(L, -2, field->name);
    }
    lua_setfield(L, *receipt, "parameters");
    lua_newtable(L);
    lua_pushstring(L, name);
    lua_setfield(L, -2, "name");
    lua_pushvalue(L, args);
    lua_setfield(L, -2, "arguments");
    lua_setfield(L, *receipt, "direct_call");
    if (params && params->async) {
        lua_newtable(L);
        lua_pushstring(L, run_tool);
        lua_setfield(L, -2, "name");
        lua_newtable(L);
        lua_pushstring(L, name);
        lua_setfield(L, -2, "script");
        lua_pushvalue(L, args);
        lua_setfield(L, -2, "args");
        lua_setfield(L, -2, "arguments");
        lua_setfield(L, *receipt, "async_call");
    }
    return 0;
}

static const xz_parameters_t untyped_parameters = {.untyped = true};

typedef struct {
    claw_xiaozhi_handle_t owner;
    const char *name, *description, *path;
    uint32_t timeout_ms;
    esp_err_t err;
} native_registration_t;

static int register_native_draft(lua_State *L)
{
    native_registration_t *r = lua_touserdata(L, 1);
    const char *source = NULL;
    if (!read_draft(L, r->path, xz_script_limit(r->owner->published), &source)) {
        uint32_t revision;
        r->err = xz_script_publish(r->owner->published, r->name, r->description, source, r->timeout_ms,
                                   &untyped_parameters, &revision);
    }
    return 0;
}

esp_err_t claw_xiaozhi_register_script(claw_xiaozhi_handle_t s, const char *name, const char *desc, const char *path, uint32_t ms)
{
    if (!s || !path || *path != '/') {
        return ESP_ERR_INVALID_ARG;
    }
    lua_State *L = luaL_newstate();
    if (!L) {
        return ESP_ERR_NO_MEM;
    }
    native_registration_t request = {.owner = s, .name = name, .description = desc, .path = path,
                                     .timeout_ms = ms, .err = ESP_ERR_INVALID_ARG
                                    };
    lua_pushcfunction(L, register_native_draft);
    lua_pushlightuserdata(L, &request);
    int status = lua_pcall(L, 1, 0, 0);
    lua_close(L);
    return status == LUA_ERRMEM ? ESP_ERR_NO_MEM : status == LUA_OK ? request.err : ESP_FAIL;
}

static int configure_script(lua_State *L, bool publish)
{
    if (!can_manage(L, publish)) {
        return claw_lua_module_error(L, "not_allowed", "Device tool registration requires a local configuration script");
    }
    luaL_checktype(L, 1, LUA_TTABLE);
    const char *name = string_field(L, 1, "name");
    const char *description = string_field(L, 1, "description");
    const char *path = string_field(L, 1, "path");
    lua_getfield(L, 1, "timeout_ms");
    lua_Integer timeout = luaL_optinteger(L, -1, XZ_TOOL_TIMEOUT_MS);
    luaL_argcheck(L, timeout > 0 && timeout <= XZ_TOOL_MAX_TIMEOUT_MS, 1, "invalid timeout_ms");
    xz_parameters_t *params;
    esp_err_t declaration_err = parameters(L, &params);
    if (declaration_err != ESP_OK) {
        return publish ? script_error(L, declaration_err) : luaL_argerror(L, 1, "script parameter declaration too large");
    }
    if (!claw_lua_runtime_path_access(L, path, false, false)) {
        return claw_lua_module_error(L, "invalid_path", "Script must be readable under a configured script root");
    }
    claw_service_ref_handle_t ref = claw_lua_module_context(L, "xiaozhi");
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(ref);
    if (!s) {
        return claw_lua_module_error(L, "unavailable", "Xiaozhi voice is disabled");
    }
    size_t limit = xz_script_limit(s->published);
    char run_tool[XZ_TOOL_NAME];
    strlcpy(run_tool, s->methods[XZ_RUN], sizeof(run_tool));
    claw_service_ref_release(ref);
    const char *source = NULL;
    int error_values = read_draft(L, path, limit, &source);
    if (error_values) {
        return error_values;
    }
    int receipt = 0;
    if (publish) {
        error_values = prepare_receipt(L, name, run_tool, params, &receipt);
        if (error_values) {
            return error_values;
        }
    }
    s = claw_service_ref_acquire(ref);
    if (!s) {
        return claw_lua_module_error(L, "unavailable", "Xiaozhi voice is disabled");
    }
    uint32_t revision;
    const xz_parameters_t *schema = !publish && !params ? &untyped_parameters : params;
    esp_err_t err = xz_script_publish(s->published, name, description, source, (uint32_t)timeout, schema, &revision);
    claw_service_ref_release(ref);
    if (err != ESP_OK) {
        return script_error(L, err);
    }
    if (publish) {
        lua_pushinteger(L, revision);
        lua_setfield(L, receipt, "revision");
    } else {
        lua_pushboolean(L, true);
    }
    return 1;
}

static int register_script(lua_State *L)
{
    return configure_script(L, false);
}

static int publish_script(lua_State *L)
{
    return configure_script(L, true);
}

static int list_scripts(lua_State *L)
{
    if (!can_manage(L, true)) {
        return claw_lua_module_error(L, "not_allowed", "Script management requires a local configuration script");
    }
    const char *cursor = lua_isnoneornil(L, 1) ? NULL : string_at(L, 1);
    claw_service_ref_handle_t ref = claw_lua_module_context(L, "xiaozhi");
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(ref);
    if (!s) {
        return claw_lua_module_error(L, "unavailable", "Xiaozhi voice is disabled");
    }
    cJSON *page = cJSON_CreateObject();
    esp_err_t err = page ? xz_script_list(s->published, cursor, page) : ESP_ERR_NO_MEM;
    claw_service_ref_release(ref);
    char *json = err == ESP_OK ? cJSON_PrintUnformatted(page) : NULL;
    cJSON_Delete(page);
    if (err == ESP_ERR_INVALID_ARG) {
        return claw_lua_module_error(L, "invalid_cursor", "Start listing published scripts again");
    }
    if (!json) {
        return script_error(L, err == ESP_OK ? ESP_ERR_NO_MEM : err);
    }
    claw_lua_json_push_owned(L, json);
    return 1;
}

static int unpublish_script(lua_State *L)
{
    if (!can_manage(L, true)) {
        return claw_lua_module_error(L, "not_allowed", "Script management requires a local configuration script");
    }
    const char *name = string_at(L, 1);
    claw_service_ref_handle_t ref = claw_lua_module_context(L, "xiaozhi");
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(ref);
    if (!s) {
        return claw_lua_module_error(L, "unavailable", "Xiaozhi voice is disabled");
    }
    esp_err_t err = xz_script_unpublish(s->published, name);
    claw_service_ref_release(ref);
    return err == ESP_OK ? result(L, err) : script_error(L, err);
}

static int open_module(lua_State *L)
{
    static const luaL_Reg methods[] = {{"start_conversation", start_conversation}, {"end_conversation", end_conversation},
        {"status", status}, {"register_script", register_script}, {"publish_script", publish_script},
        {"list_scripts", list_scripts}, {"unpublish_script", unpublish_script}, {"open_chat", xz_open_chat}, {NULL, NULL}
    };
    luaL_newlib(L, methods);
    return 1;
}

static esp_err_t install(claw_lua_runtime_handle_t lua, void *ref)
{
    return claw_lua_runtime_register_module(lua, "xiaozhi", open_module, ref, NULL);
}

const claw_lua_module_desc_t lua_module_xiaozhi_desc = {.id = "xiaozhi", .install = install};
