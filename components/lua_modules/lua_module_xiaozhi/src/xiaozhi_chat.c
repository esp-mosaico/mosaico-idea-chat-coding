/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <string.h>
#include "claw_lua_ipc.h"
#include "claw_lua_module.h"
#include "lauxlib.h"

#define XZ_VIEW "xiaozhi.chat"

// The conversation worker writes the ring. Each foreground reader has its own
// cursor and staging area, so Lua allocation never holds a lock/lease.
typedef struct {
    claw_service_ref_handle_t ref;
    uint32_t owned, generation, cursor;
    xz_turn_t row;
    xz_agent_result_t task;
} chat_view_t;

static xz_turn_t *slot(xz_chat_t *chat, uint32_t id)
{
    return &chat->turns[(id - 1) % XZ_CHAT_TURNS];
}

static xz_turn_t *current(xz_chat_t *chat, bool new_turn)
{
    if (!chat->latest || new_turn) {
        xz_turn_t *row = slot(chat, ++chat->latest);
        memset(row, 0, sizeof(*row));
        row->id = chat->latest;
    }
    xz_turn_t *row = slot(chat, chat->latest);
    row->revision = ++chat->revision;
    return row;
}

static bool append_text(char *dst, size_t size, const char *text)
{
    size_t used = strlen(dst);
    if (strlcpy(dst + used, text, size - used) < size - used) {
        return false;
    }
    // Keep a complete UTF-8 prefix, including when overflow spans two sentences.
    size_t end = size - sizeof("…");
    while (end && ((unsigned char)dst[end] & 0xc0) == 0x80) {
        --end;
    }
    memcpy(dst + end, "…", sizeof("…"));
    return true;
}

static bool tool_marker(claw_xiaozhi_handle_t s, const char *text)
{
    if (strncmp(text, "% ", 2)) {
        return false;
    }
    text += 2;
    if (!strcmp(text, XZ_ASK_AGENT "...") || !strcmp(text, XZ_GET_AGENT "...") || !strcmp(text, XZ_CANCEL_AGENT "...")) {
        return true;
    }
    for (size_t i = 0; i < s->script_count; ++i) {
        const char *name = s->scripts[i].name;
        size_t n = strlen(name);
        if (!strncmp(text, name, n) && !strcmp(text + n, "...")) {
            return true;
        }
    }
    return false;
}

void xz_chat_text(claw_xiaozhi_handle_t s, bool user, const char *text)
{
    if (!text || !*text) {
        return;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->chat && (user || !tool_marker(s, text))) {
        xz_turn_t *row = current(s->chat, user);
        s->chat->waiting = user;
        if (user) {
            append_text(row->user, sizeof(row->user), text);
        } else if (!row->reply_full) {
            row->reply_full = append_text(row->reply, sizeof(row->reply), text);
        }
    }
    xSemaphoreGive(s->mutex);
}

uint32_t xz_chat_tool(claw_xiaozhi_handle_t s, const char *name, const char *phase)
{
    uint32_t id = 0;
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->chat) {
        xz_turn_t *row = current(s->chat, false);
        strlcpy(row->tool, name, sizeof(row->tool));
        row->phase = phase;
        id = row->id;
    }
    xSemaphoreGive(s->mutex);
    return id;
}

void xz_chat_complete(claw_xiaozhi_handle_t s, uint32_t id, const char *phase)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (id && s->chat) {
        xz_turn_t *row = slot(s->chat, id);
        if (row->id == id) {
            row->phase = phase;
            row->revision = ++s->chat->revision;
        }
    }
    xSemaphoreGive(s->mutex);
}

static chat_view_t *check_view(lua_State *L)
{
    chat_view_t *v = luaL_checkudata(L, 1, XZ_VIEW);
    luaL_argcheck(L, v->ref, 1, "chat is closed");
    return v;
}

static int close_view(lua_State *L)
{
    chat_view_t *v = luaL_checkudata(L, 1, XZ_VIEW);
    if (v->ref && v->owned) {
        claw_xiaozhi_handle_t s = claw_service_ref_acquire(v->ref);
        if (s) {
            // Returning to Launcher or VM cancellation cannot end a replacement session.
            (void)xz_end(s, v->owned);
            claw_service_ref_release(v->ref);
        }
    }
    memset(v, 0, sizeof(*v));
    return 0;
}

static int control_view(lua_State *L, bool start)
{
    chat_view_t *v = check_view(L);
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(v->ref);
    if (!s) {
        return claw_lua_module_error(L, "unavailable", "Enable Xiaozhi in Services");
    }
    esp_err_t err = start ? xz_start(s, &v->owned) :
                    v->generation ? xz_end(s, v->generation) : ESP_ERR_INVALID_STATE;
    claw_service_ref_release(v->ref);
    if (err != ESP_OK) {
        return claw_lua_module_error(L, "xiaozhi_failed", esp_err_to_name(err));
    }
    lua_pushboolean(L, true);
    return 1;
}

static int start_view(lua_State *L)
{
    return control_view(L, true);
}

static int end_view(lua_State *L)
{
    return control_view(L, false);
}

static void field(lua_State *L, const char *name, const char *value)
{
    lua_pushstring(L, value);
    lua_setfield(L, -2, name);
}

static int poll_view(lua_State *L)
{
    chat_view_t *v = check_view(L);
    claw_xiaozhi_status_t status = {.state = "disabled"};
    uint32_t first = 0, newest_revision = 0;
    bool waiting = false, unavailable = false, task_changed = false;
    v->row.id = 0;
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(v->ref);
    if (s) {
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        status = s->status;
        if (status.generation != v->generation) {
            v->task.id = 0;
        }
        task_changed = xz_agent_view_locked(s, &v->task);
        const xz_chat_t *chat = s->chat;
        unavailable = s->running && !chat;
        if (chat && chat->latest) {
            waiting = chat->waiting;
            first = chat->latest >= XZ_CHAT_TURNS ? chat->latest - XZ_CHAT_TURNS + 1 : 1;
            newest_revision = chat->revision;
            uint32_t after = status.generation == v->generation ? v->cursor : 0;
            const xz_turn_t *next = NULL;
            for (size_t i = 0; i < XZ_CHAT_TURNS; ++i) {
                const xz_turn_t *row = &chat->turns[i];
                if (row->revision > after && (!next || row->revision < next->revision)) {
                    next = row;
                }
            }
            if (next) {
                v->row = *next;
            }
        }
        xSemaphoreGive(s->mutex);
        claw_service_ref_release(v->ref);
    } else {
        v->task.id = 0;
    }
    uint32_t cursor = v->row.id ? v->row.revision : newest_revision;
    lua_createtable(L, 0, 10);
    field(L, "state", status.state);
    field(L, "error", esp_err_to_name(status.error));
    if (*status.transport_error) {
        field(L, "transport_error", status.transport_error);
    }
    lua_pushinteger(L, status.generation); lua_setfield(L, -2, "generation");
    lua_pushinteger(L, first); lua_setfield(L, -2, "first");
    lua_pushinteger(L, cursor); lua_setfield(L, -2, "sequence");
    lua_pushboolean(L, cursor < newest_revision); lua_setfield(L, -2, "more");
    lua_pushboolean(L, waiting); lua_setfield(L, -2, "waiting");
    lua_pushboolean(L, unavailable); lua_setfield(L, -2, "unavailable");
    lua_pushboolean(L, v->owned && v->owned == status.generation); lua_setfield(L, -2, "owned");
    if (task_changed) {
        if (v->task.id) {
            lua_createtable(L, 0, 3);
            lua_pushinteger(L, v->task.id); lua_setfield(L, -2, "id");
            field(L, "phase", xz_agent_phase_name(v->task.phase));
            field(L, "result", v->task.text);
            memset(v->task.text, 0, sizeof(v->task.text));
        } else {
            lua_pushboolean(L, false);
        }
        lua_setfield(L, -2, "task");
    }
    if (v->row.id) {
        lua_createtable(L, 0, 5);
        lua_pushinteger(L, v->row.id); lua_setfield(L, -2, "id");
        field(L, "user", v->row.user);
        field(L, "reply", v->row.reply);
        if (v->row.phase) {
            field(L, "tool", v->row.tool);
            field(L, "phase", v->row.phase);
        }
        lua_setfield(L, -2, "turn");
        memset(&v->row, 0, sizeof(v->row));
    }
    v->generation = status.generation;
    v->cursor = cursor;
    return 1;
}

int xz_open_chat(lua_State *L)
{
    const char *instance = claw_lua_ipc_instance(L);
    const char *job = claw_lua_runtime_job_id(L);
    if (!instance || !job || strcmp(instance, job) || claw_lua_ipc_background(L)) {
        return claw_lua_module_error(L, "not_allowed", "Chat requires a foreground App");
    }
    if (luaL_newmetatable(L, XZ_VIEW)) {
        static const luaL_Reg methods[] = {
            {"start", start_view}, {"end_conversation", end_view}, {"poll", poll_view},
            {"close", close_view}, {"__close", close_view}, {"__gc", close_view}, {NULL, NULL}
        };
        luaL_setfuncs(L, methods, 0);
        lua_pushvalue(L, -1);
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
    chat_view_t *v = lua_newuserdatauv(L, sizeof(*v), 0);
    memset(v, 0, sizeof(*v));
    v->ref = claw_lua_module_context(L, "xiaozhi");
    luaL_setmetatable(L, XZ_VIEW);
    return 1;
}
