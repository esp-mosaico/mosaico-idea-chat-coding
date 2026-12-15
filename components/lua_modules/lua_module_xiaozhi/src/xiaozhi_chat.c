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
    xz_task_result_t task;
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
    size_t len = strlen(text);
    if (len < 3 || strcmp(text + len - 3, "...")) {
        return false;
    }
    if (xz_builtin_name(text, len - 3) || xz_lua_method(s, text, len - 3) ||
            (s->desktop && strlen(s->app_tool_name) == len - 3 && !strncmp(text, s->app_tool_name, len - 3))) {
        return true;
    }
    char name[XZ_TOOL_NAME];
    if (len - 3 >= sizeof(name)) {
        return false;
    }
    memcpy(name, text, len - 3);
    name[len - 3] = 0;
    xz_script_t *script = xz_script_acquire(s->published, name);
    if (!script) {
        return false;
    }
    xz_script_release(script);
    return true;
}

// A device prompt starts a separate reply without a user bubble.
void xz_chat_begin(claw_xiaozhi_handle_t s, const char *utterance)
{
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->chat) {
        xz_turn_t *row = current(s->chat, true);
        s->chat->waiting = true;
        if (utterance) {
            append_text(row->user, sizeof(row->user), utterance);
        }
    }
    xSemaphoreGive(s->mutex);
}

void xz_chat_reply(claw_xiaozhi_handle_t s, const char *text)
{
    if (!text || !*text) {
        return;
    }
    xSemaphoreTake(s->mutex, portMAX_DELAY);
    if (s->chat && !tool_marker(s, text)) {
        xz_turn_t *row = current(s->chat, false);
        s->chat->waiting = false;
        if (!row->reply_full) {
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

static uint32_t first_turn(const xz_chat_t *chat)
{
    return chat->latest >= XZ_CHAT_TURNS ? chat->latest - XZ_CHAT_TURNS + 1 : 1;
}

// An older turn may be edited after a later one, e.g. on tool completion.
// Both native and Lua readers use the same cursor without copying the ring.
static const xz_turn_t *next_turn(const xz_chat_t *chat, uint32_t after)
{
    const xz_turn_t *next = NULL;
    if (chat->revision == after) {
        return NULL;
    }
    for (size_t i = 0; i < XZ_CHAT_TURNS; ++i) {
        const xz_turn_t *row = &chat->turns[i];
        if (row->revision > after && (!next || row->revision < next->revision)) {
            next = row;
        }
    }
    return next;
}

esp_err_t claw_xiaozhi_try_read(claw_xiaozhi_handle_t s, uint32_t generation, uint32_t after,
                                claw_xiaozhi_update_t *out, const claw_xiaozhi_text_t *text)
{
    if (!s || !generation || !out || !text || !text->user || !text->reply || !text->result ||
            text->user_size < sizeof("…") || text->reply_size < sizeof("…") || text->result_size < sizeof("…")) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!xSemaphoreTake(s->mutex, 0)) {
        return ESP_ERR_NOT_FINISHED;
    }
    if (generation != s->status.generation || !s->enabled) {
        xSemaphoreGive(s->mutex);
        return ESP_ERR_INVALID_STATE;
    }
    *out = (claw_xiaozhi_update_t) {
        .status = s->status, .subtitles_unavailable = !s->chat
    };
    text->user[0] = text->reply[0] = 0;
    xz_chat_t *chat = s->chat;
    if (chat && chat->latest) {
        const xz_turn_t *last = slot(chat, chat->latest);
        out->waiting = chat->waiting;
        out->calling_tool = last->phase && !strcmp(last->phase, "running");
        out->first = first_turn(chat);
        const xz_turn_t *row = next_turn(chat, after);
        out->revision = row ? row->revision : chat->revision;
        out->more = out->revision < chat->revision;
        if (row) {
            out->turn = row->id;
            append_text(text->user, text->user_size, row->user);
            append_text(text->reply, text->reply_size, row->reply);
            strlcpy(out->tool, row->tool, sizeof(out->tool));
            out->tool_phase = row->phase;
        }
    }
    const xz_task_result_t *r = xz_task_background_locked(s);
    if (r) {
        out->background_task = r->id;
        out->task_phase = xz_task_phase_name(r->phase);
        out->task_delivery_error = r->delivery_error;
    }
    if (!r || r->phase < XZ_TASK_DONE) {
        text->result[0] = 0;
    } else if (text->completed_task != r->id) {
        text->result[0] = 0;
        append_text(text->result, text->result_size, xz_task_text(r));
    }
    xSemaphoreGive(s->mutex);
    return ESP_OK;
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
    xz_task_drop_payload(&v->task);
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
    // Also drops the staging reference if a previous Lua allocation raised.
    xz_task_drop_payload(&v->task);
    v->row.id = 0;
    claw_xiaozhi_handle_t s = claw_service_ref_acquire(v->ref);
    if (s) {
        xSemaphoreTake(s->mutex, portMAX_DELAY);
        status = s->status;
        if (status.generation != v->generation) {
            v->task.id = 0;
        }
        task_changed = xz_task_view_locked(s, &v->task);
        const xz_chat_t *chat = s->chat;
        unavailable = s->running && !chat;
        if (chat && chat->latest) {
            waiting = chat->waiting;
            first = first_turn(chat);
            newest_revision = chat->revision;
            uint32_t after = status.generation == v->generation ? v->cursor : 0;
            const xz_turn_t *next = next_turn(chat, after);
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
            field(L, "phase", xz_task_phase_name(v->task.phase));
            field(L, "result", v->task.delivery_error ? "" : xz_task_text(&v->task));
            field(L, "delivery_error", v->task.delivery_error);
            field(L, "session_error", v->task.session_error);
            xz_task_drop_payload(&v->task);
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
