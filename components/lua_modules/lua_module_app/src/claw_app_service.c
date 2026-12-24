/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "app_voice_internal.h"
#include "claw_task.h"
#include <stdatomic.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "cJSON.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#define APP_SERVICE_REPLACE_WAIT_US 1500000
#define APP_SERVICE_LOCK_MS 1000
#define APP_SERVICE_ID_BYTES 64
#define APP_SERVICE_DESKTOP_PRINCIPAL "launcher"
#define APP_ENTRY_READ_BYTES 512
#define APP_REPLY_LIMIT 32
#define APP_REPLY_TIMEOUT_US (30LL * 1000000)
static const char command_type;

static const claw_execution_context_t s_desktop_context = {
    .source = CLAW_EXECUTION_SERVICE,
    .approval_policy = CLAW_APPROVAL_DENY,
    .principal = APP_SERVICE_DESKTOP_PRINCIPAL,
};

typedef struct app_instance_t {
    struct app_instance_t *next;
    char *id;
    char *principal;
    claw_execution_source_t source;
    uint64_t session_id;
    claw_lua_job_id_t job;
    claw_lua_ipc_handle_t endpoint;
    cJSON *commands;
    bool background, ready, stopping, builtin_launcher, voice_owned, allow_voice;
    uint64_t voice_session;
} app_instance_t;
typedef struct command_reply_t {
    struct command_reply_t *next;
    claw_app_command_id_t id;
    claw_lua_job_id_t sender, target;
    char *principal, *voice_app;
    claw_result_handle_t result;
    SemaphoreHandle_t waiter; // A voice caller pins the record while awaiting the App.
    uint64_t session;
    int64_t expires, receive_until;
    bool received, closed, inline_reply;
} command_reply_t;
struct claw_app_service_t {
    claw_lua_runtime_handle_t runtime;
    SemaphoreHandle_t lock, commands_lock;
    app_instance_t *instances;
    command_reply_t *replies;
    uint64_t next_id;
    atomic_bool voice_busy;
    claw_app_service_config_t config;
    claw_lua_job_id_t flow_job; // Protected by lock; any new foreground invalidates its predecessor.
    char outgoing[CLAW_APP_COMMAND_BYTES + 1]; // Owned by commands_lock, including the encoder's NUL.
};
static app_instance_t *find_instance(claw_app_service_handle_t h, const char *id, bool by_job);
typedef struct {
    const char *id;
    char *directory, *entry, *args;
    app_instance_t *instance;
    bool voice_only, readonly;
} app_lookup_t;
static void instance_free(app_instance_t *instance)
{
    if (!instance) {
        return;
    }
    claw_lua_ipc_release(instance->endpoint);
    cJSON_Delete(instance->commands);
    free(instance->principal);
    free(instance->id);
    free(instance);
}

static bool instance_owned(const app_instance_t *instance, const claw_execution_context_t *context)
{
    return instance && context && context->principal && instance->principal &&
           instance->source == context->source && instance->session_id == context->session_id &&
           !strcmp(instance->principal, context->principal);
}

static void reply_free(command_reply_t *reply)
{
    free(reply->principal);
    free(reply->voice_app);
    claw_result_release(reply->result);
    free(reply);
}

// Called with commands_lock. Terminal endpoints cannot be reopened on restart.
static void prune(claw_app_service_handle_t h)
{
    int64_t now = esp_timer_get_time();
    for (command_reply_t **p = &h->replies; *p;) {
        command_reply_t *r = *p;
        if (r->waiter || now < r->expires + APP_REPLY_TIMEOUT_US) {
            p = &r->next;
            continue;
        }
        *p = r->next;
        reply_free(r);
    }
    for (app_instance_t **p = &h->instances; *p;) {
        app_instance_t *i = *p;
        if (!claw_lua_ipc_is_closed(i->endpoint)) {
            p = &i->next;
            continue;
        }
        for (command_reply_t *r = h->replies; r; r = r->next) {
            if (!strcmp(r->target, i->job)) {
                r->closed = true;
            }
        }
        *p = i->next;
        instance_free(i);
    }
}

// A mounted volume can still list a damaged package. Validate the entire
// entry before acknowledging a new voice launch.
static esp_err_t check_entry_readable(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return CLAW_APP_ERR_ENTRY_UNREADABLE;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        return CLAW_APP_ERR_ENTRY_UNREADABLE;
    }
    uint8_t buffer[APP_ENTRY_READ_BYTES];
    off_t remaining = st.st_size;
    while (remaining > 0) {
        size_t chunk = remaining < (off_t)sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        if (fread(buffer, 1, chunk, file) != chunk) {
            break;
        }
        remaining -= chunk;
    }
    bool complete = remaining == 0 && !ferror(file);
    return fclose(file) == 0 && complete ? ESP_OK : CLAW_APP_ERR_ENTRY_UNREADABLE;
}

typedef struct {
    app_registry_entry_cb_t visit;
    void *ctx;
} voice_visitor_t;

static esp_err_t visit_voice(const app_registry_entry_t *entry, void *ctx)
{
    const voice_visitor_t *visitor = ctx;
    return entry->allow_voice ? visitor->visit(entry, visitor->ctx) : ESP_OK;
}

esp_err_t claw_app_service_foreach_voice(claw_app_service_handle_t h, app_registry_entry_cb_t visit, void *ctx)
{
    voice_visitor_t visitor = {.visit = visit, .ctx = ctx};
    return h && visit ? app_registry_foreach(visit_voice, &visitor) : ESP_ERR_INVALID_ARG;
}

static esp_err_t lookup(const app_registry_entry_t *entry, void *ctx)
{
    app_lookup_t *result = ctx;
    if (strcmp(result->id, entry->app_id) || (result->voice_only && !entry->allow_voice)) {
        return ESP_OK;
    }
    result->directory = strdup(entry->app_dir);
    result->entry = strdup(entry->entry);
    result->args = strdup(entry->args_json);
    result->readonly = entry->manage_mode == APP_REGISTRY_MANAGE_MODE_READONLY;
    if (result->instance) {
        result->instance->id = strdup(entry->app_id);
        result->instance->background = entry->background;
        result->instance->allow_voice = entry->allow_voice;
        if (entry->commands_json) {
            result->instance->commands = cJSON_Parse(entry->commands_json);
        }
        if (!result->instance->id || (entry->commands_json && !result->instance->commands)) {
            return ESP_ERR_NO_MEM;
        }
    }
    return result->directory && result->entry && result->args ? ESP_OK : ESP_ERR_NO_MEM;
}

static void lookup_free(app_lookup_t *entry)
{
    free(entry->directory);
    free(entry->entry);
    free(entry->args);
}

static esp_err_t active_app(claw_app_service_handle_t h, const char *id)
{
    app_lookup_t entry = {.id = id};
    esp_err_t err = app_registry_foreach(lookup, &entry);
    const claw_execution_context_t host = {.source = CLAW_EXECUTION_SERVICE, .principal = "app-management"};
    if (err == ESP_OK) {
        bool busy = false;
        err = claw_lua_runtime_has_active(h->runtime, &host, id, entry.directory, &busy);
        if (err == ESP_OK && busy) {
            err = CLAW_LUA_ERR_BUSY;
        }
    }
    lookup_free(&entry);
    return err;
}

esp_err_t claw_app_service_create(const claw_app_service_config_t *config, claw_app_service_handle_t *out)
{
    if (!config || !config->runtime || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    claw_app_service_handle_t h = calloc(1, sizeof(*h));
    if (!h) {
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&h->voice_busy, false);
    h->runtime = config->runtime;
    h->config = *config;
    h->lock = xSemaphoreCreateMutex();
    h->commands_lock = xSemaphoreCreateMutex();
    if (!h->lock || !h->commands_lock) {
        claw_app_service_delete(h);
        return ESP_ERR_NO_MEM;
    }
    *out = h;
    return ESP_OK;
}

esp_err_t claw_app_service_delete(claw_app_service_handle_t h)
{
    if (h) {
        if (atomic_load(&h->voice_busy)) {
            return ESP_ERR_INVALID_STATE;
        }
        while (h->instances) {
            app_instance_t *i = h->instances;
            h->instances = i->next;
            instance_free(i);
        }
        while (h->replies) {
            command_reply_t *r = h->replies;
            h->replies = r->next;
            reply_free(r);
        }
        if (h->commands_lock) {
            vSemaphoreDelete(h->commands_lock);
        }
        if (h->lock) {
            vSemaphoreDelete(h->lock);
        }
        free(h);
    }
    return ESP_OK;
}

static esp_err_t append(const app_registry_entry_t *entry, void *ctx)
{
    cJSON *item = cJSON_CreateObject();
    if (!item || !cJSON_AddStringToObject(item, "app_id", entry->app_id) ||
            !cJSON_AddStringToObject(item, "directory", entry->app_dir) || !cJSON_AddStringToObject(item, "entry", entry->entry) ||
            !cJSON_AddStringToObject(item, "display_name", entry->display_name) ||
            !cJSON_AddStringToObject(item, "run_mode", entry->background ? "background" : "foreground") ||
            !cJSON_AddStringToObject(item, "manage_mode", entry->manage_mode == APP_REGISTRY_MANAGE_MODE_RUNTIME ? "runtime" : "readonly") ||
            !cJSON_AddBoolToObject(item, "visible", entry->visible) ||
            !cJSON_AddBoolToObject(item, "allow_voice", entry->allow_voice)) {
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    if (!cJSON_AddItemToArray(ctx, item)) {
        cJSON_Delete(item);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

const claw_execution_context_t *claw_app_service_desktop_context(void)
{
    return &s_desktop_context;
}

esp_err_t claw_app_service_list(claw_app_service_handle_t h, char **out_json)
{
    if (!h || !out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;
    cJSON *items = cJSON_CreateArray();
    esp_err_t err = items ? app_registry_foreach(append, items) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        xSemaphoreTake(h->commands_lock, portMAX_DELAY);
        prune(h);
        cJSON *item;
        cJSON_ArrayForEach(item, items) {
            const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "app_id"));
            bool running = id && find_instance(h, id, false) != NULL;
            if (!cJSON_AddBoolToObject(item, "running", running)) {
                err = ESP_ERR_NO_MEM;
                break;
            }
        }
        xSemaphoreGive(h->commands_lock);
    }
    if (err == ESP_OK) {
        *out_json = cJSON_PrintUnformatted(items);
        if (!*out_json) {
            err = ESP_ERR_NO_MEM;
        }
    }
    cJSON_Delete(items);
    return err;
}

typedef struct {
    claw_app_service_handle_t service;
    bool hub;
} flow_exit_t;

// The runtime pins the terminal result during this callback, even for a one-line script.
static void flow_complete(const char *job, claw_lua_job_status_t status, void *ctx)
{
    flow_exit_t *exit = ctx;
    claw_app_service_handle_t h = exit->service;
    if (status != CLAW_LUA_JOB_STOPPED && h->config.on_exit) {
        claw_result_handle_t result = NULL;
        const char *json = NULL;
        if (status == CLAW_LUA_JOB_DONE &&
                claw_lua_runtime_acquire_result(h->runtime, job, &s_desktop_context, &result) == ESP_OK &&
                claw_result_kind(result) == CLAW_RESULT_VALUE) {
            json = claw_result_data(result);
        }
        h->config.on_exit(job, exit->hub, status, json, h->config.exit_ctx);
        claw_result_release(result);
    }
    free(exit);
    exit = NULL;
}

static esp_err_t start_app_internal(claw_app_service_handle_t h, const char *id, const char *args_json,
                                    claw_app_start_mode_t mode, const claw_execution_context_t *context,
                                    claw_lua_job_id_t out_id, app_voice_launch_t *voice, const char *previous)
{
    if (!h || !app_registry_id_is_valid(id) || !context || !out_id ||
            (mode != CLAW_APP_START_STRICT && mode != CLAW_APP_START_REPLACE &&
             mode != CLAW_APP_START_REUSE_OR_REPLACE)) {
        return ESP_ERR_INVALID_ARG;
    }
    app_instance_t *instance = NULL;
    app_lookup_t entry = {0};
    flow_exit_t *exit = NULL;
    esp_err_t err = ESP_OK;
    bool allow_reuse = (mode == CLAW_APP_START_REUSE_OR_REPLACE);
    int64_t deadline = esp_timer_get_time() + APP_SERVICE_REPLACE_WAIT_US;
    bool cancel_sent = false;
    claw_lua_job_id_t cancelled_job = {0};
    for (;;) {
        if (xSemaphoreTake(h->lock, pdMS_TO_TICKS(APP_SERVICE_LOCK_MS)) != pdTRUE) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        if (previous && (!previous[0] || strcmp(previous, h->flow_job) != 0)) {
            xSemaphoreGive(h->lock);
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        instance = calloc(1, sizeof(*instance));
        if (instance) {
            instance->source = context->source;
            instance->session_id = context->session_id;
            instance->principal = context->principal ? strdup(context->principal) : NULL;
        }
        entry = (app_lookup_t) {
            .id = id, .instance = instance, .voice_only = voice != NULL
        };
        // Keep h->lock across registry lookup and submission so install/remove/publish cannot race start.
        err = (instance && instance->principal) ? app_registry_foreach(lookup, &entry) : ESP_ERR_NO_MEM;
        if (err == ESP_OK && !entry.entry) {
            err = ESP_ERR_NOT_FOUND;
        }
        if (err == ESP_OK && previous && (instance->background || !entry.readonly)) {
            err = ESP_ERR_INVALID_STATE;
        }
        // Only an explicit read-only desktop or voice launch may enter the hub flow.
        bool flow_source = voice ? !voice->command
                           : (context->source == s_desktop_context.source &&
                              context->principal && strcmp(context->principal, APP_SERVICE_DESKTOP_PRINCIPAL) == 0);
        if (err == ESP_OK && entry.readonly && flow_source && !instance->background &&
                h->config.hub_id && h->config.on_exit && (previous || strcmp(id, h->config.hub_id) == 0)) {
            exit = calloc(1, sizeof(*exit));
            if (exit) {
                exit->service = h;
                exit->hub = strcmp(id, h->config.hub_id) == 0;
            } else {
                err = ESP_ERR_NO_MEM;
            }
        }
        bool auto_start = true;
        if (err == ESP_OK && voice && voice->command) {
            err = app_voice_validate(instance->commands, voice, &auto_start);
        }
        if (err != ESP_OK) {
            xSemaphoreGive(h->lock);
            break;
        }
        claw_execution_context_t launch_ctx = *context;
        if (voice) {
            // Voice-started Apps outlive the caller's turn deadline.
            launch_ctx.deadline_us = 0;
            voice->background = instance->background;
            instance->voice_owned = true;
            instance->voice_session = context->session_id;
        }
        bool replace = (mode != CLAW_APP_START_STRICT) && !instance->background;
        char name[CLAW_LUA_JOB_NAME_SIZE];
        snprintf(name, sizeof(name), "app:%.*s", (int)sizeof(name) - 5, id);
        const claw_lua_request_t request = {.path = entry.entry, .args_json = args_json ? args_json : entry.args,
                                            .name = strlen(id) + 5 <= sizeof(name) ? name : NULL,
                                            .exclusive = instance->background ? NULL : "display", .replace = replace,
                                            .timeout_set = true, .timeout_ms = 0,
                                            .on_complete = exit ? flow_complete : NULL, .completion_ctx = exit
                                           };
        const claw_lua_ipc_config_t ipc = {.app_id = id, .background = instance->background,
                                           .depth = instance->commands ? CLAW_IPC_DEFAULT_DEPTH : 0,
                                           .item_bytes = instance->commands ? CLAW_APP_COMMAND_BYTES : 0
                                          };
        claw_lua_job_id_t conflict_job = {0};
        bool has_conflict = false;
        bool can_reuse = false;
        bool can_cancel = false;
        bool voice_reused = false;

        xSemaphoreTake(h->commands_lock, portMAX_DELAY);
        prune(h);
        for (app_instance_t *i = h->instances; i; i = i->next) {
            bool same_app = !strcmp(i->id, id);
            if (voice && same_app) {
                // A registry reload cannot grant access to a previously private instance.
                if (!i->allow_voice) {
                    err = ESP_ERR_NOT_ALLOWED;
                    has_conflict = true;
                    break;
                }
                if (i->stopping || i->background != instance->background) {
                    err = CLAW_LUA_ERR_BUSY;
                    has_conflict = true;
                    break;
                }
                memcpy(out_id, i->job, sizeof(i->job));
                voice->reused = true;
                voice_reused = true;
                has_conflict = true;
                break;
            }
            if (!same_app && (instance->background || i->background)) {
                continue;
            }
            has_conflict = true;
            memcpy(conflict_job, i->job, sizeof(conflict_job));
            bool owned = instance_owned(i, context);
            can_reuse = allow_reuse && same_app && owned;
            can_cancel = replace && owned;
            break;
        }
        if (voice_reused || (voice && has_conflict)) {
            xSemaphoreGive(h->commands_lock);
            xSemaphoreGive(h->lock);
            break;
        }
        if (!has_conflict) {
            if (!auto_start) {
                err = APP_VOICE_OFFLINE;
                xSemaphoreGive(h->commands_lock);
                xSemaphoreGive(h->lock);
                break;
            }
            if (voice) {
                // Let running Apps exchange commands while storage is checked.
                xSemaphoreGive(h->commands_lock);
                err = check_entry_readable(entry.entry);
                xSemaphoreTake(h->commands_lock, portMAX_DELAY);
                if (err == ESP_OK && voice->request->stop_requested(voice->request->ctx)) {
                    err = ESP_ERR_TIMEOUT;
                }
            }
            if (err == ESP_OK) {
                instance->builtin_launcher = !voice && !previous && entry.readonly && !instance->background &&
                                             context->source == s_desktop_context.source &&
                                             !strcmp(context->principal, APP_SERVICE_DESKTOP_PRINCIPAL);
                err = claw_lua_ipc_submit(h->runtime, &request, &launch_ctx, &ipc, out_id, &instance->endpoint);
            }
            if (err == ESP_OK) {
                if (!instance->background) {
                    if (request.on_complete) {
                        memcpy(h->flow_job, out_id, sizeof(h->flow_job));
                    } else {
                        h->flow_job[0] = '\0';
                    }
                }
                exit = NULL; // Successful submission transfers cleanup to the runtime.
                memcpy(instance->job, out_id, sizeof(instance->job));
                instance->next = h->instances;
                h->instances = instance;
                instance = NULL;
            }
            xSemaphoreGive(h->commands_lock);
            xSemaphoreGive(h->lock);
            // A closing instance may leave h->instances before its VM clears job->active.
            if (err == CLAW_LUA_ERR_BUSY && replace && esp_timer_get_time() < deadline) {
                free(exit);
                exit = NULL;
                instance_free(instance);
                instance = NULL;
                lookup_free(&entry);
                entry = (app_lookup_t) {
                    0
                };
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            break;
        }
        xSemaphoreGive(h->commands_lock);
        xSemaphoreGive(h->lock);
        free(exit);
        exit = NULL;
        instance_free(instance);
        instance = NULL;
        lookup_free(&entry);
        entry = (app_lookup_t) {
            0
        };

        // Check live runtime state outside commands_lock so external cancels/exits are never shadowed.
        if (can_reuse) {
            claw_lua_job_state_t state;
            if (claw_lua_runtime_job_state(h->runtime, CLAW_LUA_JOB_BY_ID, conflict_job, context, &state) == ESP_OK &&
                    state.status != CLAW_LUA_JOB_STOPPING && !claw_lua_job_status_terminal(state.status)) {
                memcpy(out_id, conflict_job, sizeof(conflict_job));
                err = ESP_OK;
                break;
            }
        }
        if (!can_cancel) {
            err = CLAW_LUA_ERR_BUSY;
            break;
        }
        if (!cancel_sent || strcmp(cancelled_job, conflict_job) != 0) {
            esp_err_t cancel_err = claw_lua_runtime_cancel(h->runtime, CLAW_LUA_JOB_BY_ID, conflict_job, context, NULL);
            if (cancel_err != ESP_OK && cancel_err != ESP_ERR_NOT_FOUND) {
                err = CLAW_LUA_ERR_BUSY;
                break;
            }
            memcpy(cancelled_job, conflict_job, sizeof(cancelled_job));
            cancel_sent = true;
        }
        if (esp_timer_get_time() >= deadline) {
            err = CLAW_LUA_ERR_BUSY;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    free(exit);
    exit = NULL;
    instance_free(instance);
    lookup_free(&entry);
    return err;
}

esp_err_t claw_app_service_start(claw_app_service_handle_t h, const char *id, const char *args_json,
                                 claw_app_start_mode_t mode, const claw_execution_context_t *context,
                                 claw_lua_job_id_t out_id)
{
    return start_app_internal(h, id, args_json, mode, context, out_id, NULL, NULL);
}

esp_err_t claw_app_service_start_next(claw_app_service_handle_t h, const char *previous, const char *id,
                                      const char *args_json, claw_lua_job_id_t out_id)
{
    if (!previous) {
        return ESP_ERR_INVALID_ARG;
    }
    return start_app_internal(h, id, args_json, CLAW_APP_START_STRICT, &s_desktop_context, out_id, NULL, previous);
}

esp_err_t app_voice_launch(claw_app_service_handle_t h, const char *id, app_voice_launch_t *voice,
                           claw_lua_job_id_t job)
{
    return start_app_internal(h, id, NULL, CLAW_APP_START_STRICT, voice->request->execution, job, voice, NULL);
}

esp_err_t claw_app_service_stop(claw_app_service_handle_t h, const char *id,
                                const claw_execution_context_t *context, char *stopped_id, size_t stopped_size)
{
    if (stopped_id && stopped_size) {
        stopped_id[0] = '\0';
    }
    if (!h || !context || (id && !app_registry_id_is_valid(id))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(h->lock, pdMS_TO_TICKS(APP_SERVICE_LOCK_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    prune(h);
    app_instance_t *target = id ? find_instance(h, id, false) : NULL;
    if (!id) {
        for (app_instance_t *i = h->instances; i; i = i->next) {
            if (!i->background) {
                target = i;
                break;
            }
        }
    }
    if (!target) {
        xSemaphoreGive(h->commands_lock);
        xSemaphoreGive(h->lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (!instance_owned(target, context)) {
        xSemaphoreGive(h->commands_lock);
        xSemaphoreGive(h->lock);
        return ESP_ERR_NOT_ALLOWED;
    }
    claw_lua_job_id_t job;
    char found_id[APP_SERVICE_ID_BYTES];
    memcpy(job, target->job, sizeof(job));
    snprintf(found_id, sizeof(found_id), "%s", target->id);
    xSemaphoreGive(h->commands_lock);

    esp_err_t err = claw_lua_runtime_cancel(h->runtime, CLAW_LUA_JOB_BY_ID, job, context, NULL);
    if (err == ESP_OK && stopped_id && stopped_size) {
        snprintf(stopped_id, stopped_size, "%s", found_id);
    }
    xSemaphoreGive(h->lock);
    return err;
}

esp_err_t claw_app_service_status(claw_app_service_handle_t h, const char *job_id,
                                  const claw_execution_context_t *context, char **out_json)
{
    if (!h || !job_id || !job_id[0] || !context || !out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;
    claw_lua_job_snapshot_t snapshot = {0};
    esp_err_t err = claw_lua_runtime_get(h->runtime, CLAW_LUA_JOB_BY_ID, job_id, context, &snapshot);
    if (err != ESP_OK) {
        return err;
    }
    char *copy = snapshot.json ? strdup(snapshot.json) : NULL;
    claw_lua_runtime_snapshot_free(&snapshot);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }
    *out_json = copy;
    return ESP_OK;
}

esp_err_t claw_app_service_publish(claw_app_service_handle_t h, const char *id)
{
    if (!h || !app_registry_id_is_valid(id)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(h->lock, pdMS_TO_TICKS(APP_SERVICE_LOCK_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = active_app(h, id);
    if (err == ESP_OK) {
        err = app_registry_publish(id);
    }
    xSemaphoreGive(h->lock);
    return err;
}

esp_err_t claw_app_service_install(claw_app_service_handle_t h, const app_registry_install_config_t *config,
                                   app_registry_install_result_t *out)
{
    if (!h || !config || !app_registry_id_is_valid(config->app_id)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(h->lock, pdMS_TO_TICKS(APP_SERVICE_LOCK_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = active_app(h, config->app_id);
    if (err == ESP_OK) {
        err = app_registry_install(config, out);
    }
    xSemaphoreGive(h->lock);
    return err;
}

esp_err_t claw_app_service_remove(claw_app_service_handle_t h, const char *id, const char *expected)
{
    if (!h || !app_registry_id_is_valid(id)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(h->lock, pdMS_TO_TICKS(APP_SERVICE_LOCK_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = active_app(h, id);
    char revision[APP_PACKAGE_REVISION_SIZE];
    if (err == ESP_OK && expected) {
        err = app_registry_revision(id, revision);
        if (err == ESP_OK && strcmp(revision, expected)) {
            err = ESP_ERR_INVALID_STATE;
        }
    }
    if (err == ESP_OK) {
        err = app_registry_remove(id);
    }
    xSemaphoreGive(h->lock);
    return err;
}

static app_instance_t *find_instance(claw_app_service_handle_t h, const char *id, bool by_job)
{
    for (app_instance_t *i = h->instances; id && i; i = i->next) {
        if (!strcmp(id, by_job ? i->job : i->id)) {
            return i;
        }
    }
    return NULL;
}

static bool permitted(claw_app_service_handle_t h, const cJSON *acl, const claw_app_command_source_t *source)
{
    const cJSON *item;
    if (source->instance) {
        app_instance_t *sender = find_instance(h, source->instance, true);
        if (!sender) {
            return false;
        }
        cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(acl, "apps"))
        if (!strcmp(item->valuestring, sender->id)) {
            return true;
        }
    } else if (source->rule && source->host && source->host->source == CLAW_EXECUTION_ROUTER && source->host->principal) {
        cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(acl, "rules"))
        if (!strcmp(cJSON_GetObjectItemCaseSensitive(item, "id")->valuestring, source->rule) &&
                !strcmp(cJSON_GetObjectItemCaseSensitive(item, "principal")->valuestring, source->host->principal)) {
            return true;
        }
    }
    return false;
}

static command_reply_t *find_reply(claw_app_service_handle_t h, const char *id)
{
    for (command_reply_t *r = h->replies; r; r = r->next) {
        if (!strcmp(r->id, id)) {
            return r;
        }
    }
    return NULL;
}

static esp_err_t reserve_reply(claw_app_service_handle_t h, const claw_app_command_source_t *source,
                               app_instance_t *target, command_reply_t **out)
{
    unsigned count = 0;
    command_reply_t **delivered = NULL;
    for (command_reply_t **link = &h->replies; *link; link = &(*link)->next) {
        ++count;
        if ((*link)->inline_reply) {
            delivered = link;
        }
    }
    if (h->next_id == UINT64_MAX || (count >= APP_REPLY_LIMIT && !delivered)) {
        return CLAW_LUA_ERR_BUSY;
    }
    // An inline value can be reclaimed before any pending or unresolved receipt.
    if (count >= APP_REPLY_LIMIT) {
        command_reply_t *old = *delivered;
        *delivered = old->next;
        reply_free(old);
    }
    command_reply_t *r = calloc(1, sizeof(*r));
    if (!r) {
        return ESP_ERR_NO_MEM;
    }
    if (source->instance) {
        memcpy(r->sender, source->instance, sizeof(r->sender));
    } else {
        r->principal = strdup(source->host->principal);
        if (!r->principal) {
            reply_free(r);
            return ESP_ERR_NO_MEM;
        }
        r->session = source->host->session_id;
    }
    memcpy(r->target, target->job, sizeof(r->target));
    snprintf(r->id, sizeof(r->id), "%016" PRIx64, ++h->next_id);
    r->expires = esp_timer_get_time() + APP_REPLY_TIMEOUT_US;
    r->receive_until = r->expires;
    *out = r;
    return ESP_OK;
}

// A NULL buffer measures the packet. The inbox uses the fixed prefix for receipt
// lookup before decoding JSON. Only the encoder needs a trailing NUL for the JSON.
static esp_err_t encode_command(char *packet, const char *command, const char *payload,
                                const char *reply_id, size_t *packet_bytes)
{
    const size_t prefix = CLAW_APP_COMMAND_ID_SIZE;
    const size_t capacity = CLAW_APP_COMMAND_BYTES - prefix + 1;
    int bytes = snprintf(packet ? packet + prefix : NULL, packet ? capacity : 0,
                         "{\"command\":\"%s\",\"payload\":%s%s%s%s}", command, payload,
                         reply_id ? ",\"command_id\":\"" : "", reply_id ? reply_id : "", reply_id ? "\"" : "");
    if (bytes < 0 || (size_t)bytes >= capacity) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (packet) {
        memset(packet, 0, prefix);
        if (reply_id) {
            memcpy(packet, reply_id, prefix);
        }
        *packet_bytes = prefix + (size_t)bytes;
    }
    return ESP_OK;
}

esp_err_t app_command_check_with_reply(const char *command, const char *payload)
{
    claw_app_command_id_t id;
    memset(id, '0', sizeof(id) - 1);
    id[sizeof(id) - 1] = '\0';
    return encode_command(NULL, command, payload, id, NULL);
}

static esp_err_t send_command(claw_app_service_handle_t h, const claw_app_command_source_t *source,
                              const char *id, const char *command, const char *payload, claw_app_command_id_t reply_id,
                              const char *voice_job, SemaphoreHandle_t waiter)
{
    if (!h || !source || !app_registry_id_is_valid(id) || !app_registry_id_is_valid(command) || !payload) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(payload) >= CLAW_APP_COMMAND_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (xSemaphoreTake(h->commands_lock, source->rule ? 0 : pdMS_TO_TICKS(APP_SERVICE_LOCK_MS)) != pdTRUE) {
        return source->rule ? ESP_ERR_NOT_FINISHED : ESP_ERR_TIMEOUT;
    }
    prune(h);
    app_instance_t *target = find_instance(h, id, false);
    esp_err_t err = target ? ESP_OK : ESP_ERR_NOT_FOUND;
    command_reply_t *r = NULL;
    const cJSON *acl = target ? cJSON_GetObjectItemCaseSensitive(target->commands, command) : NULL;
    // Voice validation and admission must refer to the very same running instance.
    if (voice_job && (!target || strcmp(target->job, voice_job) || target->stopping)) {
        err = APP_VOICE_OFFLINE;
    } else if (target && !(voice_job ? target->allow_voice && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(acl, "allow_voice")) :
                           permitted(h, acl, source))) {
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && reply_id) {
        err = reserve_reply(h, source, target, &r);
        if (r && voice_job) {
            r->voice_app = strdup(id);
            if (!r->voice_app) {
                err = ESP_ERR_NO_MEM;
            }
            int64_t deadline = source->host->deadline_us;
            if (deadline && deadline < r->receive_until) {
                r->receive_until = deadline;
            }
            if (esp_timer_get_time() >= r->receive_until) {
                err = ESP_ERR_TIMEOUT;
            }
        }
    }
    if (err == ESP_OK) {
        // Identifiers are validated ASCII. Payload is one encoded value from a trusted binding.
        size_t bytes;
        err = encode_command(h->outgoing, command, payload, r ? r->id : NULL, &bytes);
        if (err == ESP_OK) {
            err = claw_lua_ipc_send_typed(target->endpoint, &command_type, h->outgoing, bytes);
        }
    }
    if (r) {
        if (err == ESP_OK) {
            r->waiter = waiter;
            memcpy(reply_id, r->id, sizeof(r->id));
            r->next = h->replies;
            h->replies = r;
        } else {
            reply_free(r);
        }
    }
    xSemaphoreGive(h->commands_lock);
    return err == ESP_ERR_INVALID_STATE ? ESP_ERR_NOT_FOUND : err;
}

esp_err_t claw_app_service_send_command(claw_app_service_handle_t h, const claw_app_command_source_t *source,
                                        const char *id, const char *command, const char *payload, claw_app_command_id_t reply_id)
{
    return send_command(h, source, id, command, payload, reply_id, NULL, NULL);
}

esp_err_t claw_app_service_receive_command(claw_app_service_handle_t h, claw_lua_ipc_handle_t endpoint,
                                           char *buffer, size_t capacity, size_t *length)
{
    if (!h || !endpoint || !buffer || !length) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    esp_err_t err = claw_lua_ipc_recv_typed(endpoint, &command_type, buffer, capacity, length);
    if (err == ESP_OK && buffer[0]) {
        command_reply_t *r = find_reply(h, buffer);
        if (!r || r->closed || esp_timer_get_time() >= r->receive_until) {
            err = ESP_ERR_TIMEOUT;
        } else {
            r->received = true;
        }
    }
    xSemaphoreGive(h->commands_lock);
    return err;
}

esp_err_t claw_app_service_reply(claw_app_service_handle_t h, const char *instance, const char *id, const char *json)
{
    if (!h || !id || !json || !instance) {
        return ESP_ERR_NOT_ALLOWED;
    }
    if (strlen(json) >= CLAW_APP_COMMAND_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    prune(h);
    command_reply_t *r = find_reply(h, id);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (r && !strcmp(r->target, instance) && r->received && !r->closed) {
        if (r->result) {
            err = ESP_ERR_INVALID_STATE;
        } else if (esp_timer_get_time() >= r->expires) {
            err = ESP_ERR_TIMEOUT;
        } else {
            r->result = claw_result_take(CLAW_RESULT_VALUE, strdup(json));
            err = r->result ? ESP_OK : ESP_ERR_NO_MEM;
            if (r->waiter) {
                xSemaphoreGive(r->waiter);
            }
        }
    }
    xSemaphoreGive(h->commands_lock);
    return err;
}

static const char *reply_status(const command_reply_t *r)
{
    if (r->result) {
        return "replied";
    }
    if (r->voice_app && !r->waiter) {
        return r->received ? "unknown" : "not_delivered";
    }
    return !r->closed && esp_timer_get_time() < r->expires ? "pending" :
           r->received ? "unknown" : "not_delivered";
}

esp_err_t claw_app_service_command_result(claw_app_service_handle_t h, const claw_app_command_source_t *source,
                                          const char *id, char **out)
{
    if (!h || !source || !id || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    prune(h);
    command_reply_t *r = find_reply(h, id);
    bool authorized = r && !r->voice_app && !r->waiter && (source->instance ? !strcmp(r->sender, source->instance) :
                                                           r->principal && source->host && (source->host->source == CLAW_EXECUTION_CONSOLE ||
                                                                                            (source->host->source == CLAW_EXECUTION_ROUTER && source->host->session_id == r->session &&
                                                                                             source->host->principal && !strcmp(r->principal, source->host->principal))));
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (authorized) {
        const char *status = reply_status(r);
        err = asprintf(out, "{\"status\":\"%s\"%s%s}", status, r->result ? ",\"value\":" : "", r->result ? claw_result_data(r->result) : "") < 0 ?
              ESP_ERR_NO_MEM : ESP_OK;
    }
    xSemaphoreGive(h->commands_lock);
    return err;
}

bool claw_app_service_is_builtin_launcher_job(claw_app_service_handle_t h, const char *job, const char *app_id)
{
    if (!h || !job || !app_id) {
        return false;
    }
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    const app_instance_t *i = find_instance(h, job, true);
    bool allowed = i && !claw_lua_ipc_is_closed(i->endpoint) && !i->stopping && i->builtin_launcher && !strcmp(i->id, app_id);
    xSemaphoreGive(h->commands_lock);
    return allowed;
}

esp_err_t claw_app_service_ready(claw_app_service_handle_t h, const char *job)
{
    if (!h || !job) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    prune(h);
    app_instance_t *instance = find_instance(h, job, true);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (instance && !instance->stopping) {
        instance->ready = true;
        err = ESP_OK;
    }
    xSemaphoreGive(h->commands_lock);
    return err;
}

esp_err_t app_voice_state(claw_app_service_handle_t h, const char *id, const claw_app_voice_request_t *request,
                          bool stop, claw_lua_job_id_t job, const char **state)
{
    esp_err_t err = ESP_OK;
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    prune(h);
    app_instance_t *i = find_instance(h, id, false);
    if (!i || !i->allow_voice) {
        *state = "stopped";
        job[0] = 0;
    } else {
        if (stop && (!i->voice_owned || i->voice_session != request->execution->session_id)) {
            err = ESP_ERR_NOT_ALLOWED;
        } else if (stop && request->stop_requested(request->ctx)) {
            err = ESP_ERR_TIMEOUT;
        } else if (stop && !i->stopping) {
            err = claw_lua_runtime_cancel(h->runtime, CLAW_LUA_JOB_BY_ID, i->job, request->execution, NULL);
            i->stopping = err == ESP_OK;
        }
        memcpy(job, i->job, sizeof(i->job));
        *state = i->stopping ? "stopping" : i->ready ? "ready" : "running";
    }
    xSemaphoreGive(h->commands_lock);
    return err;
}

// The App worker waits outside the voice and Router tasks. The semaphore
// wakes on an actual reply. Also observe cancellation and target exit at bounded intervals.
#define APP_VOICE_CHECK_MS 20
#define APP_VOICE_STACK_BYTES (12 * 1024)
#define APP_VOICE_PRIORITY 4

// Receipt fields are validated identifiers or internal constants. The App's
// JSON is included only in a successful query by the originating conversation.
static claw_result_handle_t voice_receipt(const command_reply_t *r, const char *error)
{
    const char *status = error ? (r->received ? "unknown" : "not_delivered") : reply_status(r);
    char *json = NULL;
    int n = asprintf(&json, "{\"app_id\":\"%s\",\"command_id\":\"%s\",\"status\":\"%s\"%s%s%s%s%s}",
                     r->voice_app, r->id, status, error ? ",\"delivery_error\":\"" : "", error ? error : "", error ? "\"" : "",
                     !error && r->result ? ",\"value\":" : "", !error && r->result ? claw_result_data(r->result) : "");
    return n < 0 ? NULL : claw_result_take(error ? CLAW_RESULT_ERROR : CLAW_RESULT_VALUE, json);
}

esp_err_t app_voice_command_result(claw_app_service_handle_t h, const claw_app_voice_request_t *request,
                                   const char *app_id, const char *id, claw_result_handle_t *result)
{
    xSemaphoreTake(h->commands_lock, portMAX_DELAY);
    prune(h);
    const command_reply_t *r = find_reply(h, id);
    const claw_execution_context_t *caller = request->execution;
    esp_err_t err = APP_VOICE_NO_RECEIPT;
    if (r && r->voice_app && !r->waiter && !strcmp(r->voice_app, app_id) &&
            r->session == caller->session_id && !strcmp(r->principal, caller->principal)) {
        *result = voice_receipt(r, NULL);
        err = *result ? ESP_OK : ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(h->commands_lock);
    return err;
}

esp_err_t app_voice_invoke(claw_app_service_handle_t h, const char *id, const char *job,
                           const app_voice_launch_t *launch, const char *payload, claw_result_handle_t *result)
{
    const claw_app_voice_request_t *request = launch->request;
    const claw_app_command_source_t source = {.host = request->execution};
    claw_app_command_id_t command_id;
    SemaphoreHandle_t waiter = xSemaphoreCreateBinary();
    if (!waiter) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = request->stop_requested(request->ctx) ? ESP_ERR_TIMEOUT :
                    send_command(h, &source, id, launch->command, payload, command_id, job, waiter);
    if (err == ESP_OK) {
        for (;;) {
            xSemaphoreTake(waiter, pdMS_TO_TICKS(APP_VOICE_CHECK_MS) + 1);
            bool stop = request->stop_requested(request->ctx);
            xSemaphoreTake(h->commands_lock, portMAX_DELAY);
            prune(h);
            command_reply_t *r = find_reply(h, command_id);
            if (r && !stop && !r->result && !r->closed && esp_timer_get_time() < r->receive_until) {
                xSemaphoreGive(h->commands_lock);
                continue;
            }
            if (r) {
                // Withdraw an unconsumed message. An App that already received
                // it may still reply until the ordinary App reply deadline.
                r->waiter = NULL;
                r->closed |= !r->received;
                if (request->timeout_reply) {
                    *request->timeout_reply = voice_receipt(r, "timeout");
                }
                if (stop || esp_timer_get_time() >= r->receive_until) {
                    err = ESP_ERR_TIMEOUT;
                } else if (r->result) {
                    r->inline_reply = true;
                    *result = claw_result_retain(r->result);
                } else {
                    err = r->received ? APP_VOICE_UNKNOWN : APP_VOICE_UNDELIVERED;
                    *result = voice_receipt(r, "app_exited");
                }
            } else {
                err = ESP_ERR_NOT_FOUND;
            }
            xSemaphoreGive(h->commands_lock);
            break;
        }
    }
    vSemaphoreDelete(waiter);
    return err;
}

typedef struct {
    claw_app_service_handle_t service;
    claw_app_voice_request_t request;
} voice_work_t;

static void voice_worker(void *arg)
{
    voice_work_t *work = arg;
    claw_result_handle_t result = NULL;
    esp_err_t err = app_voice_execute(work->service, &work->request, &result);
    atomic_store(&work->service->voice_busy, false);
    work->request.complete(work->request.ctx, err, result);
    free(work);
    claw_task_delete(NULL);
}

esp_err_t claw_app_service_voice_async(claw_app_service_handle_t h, const claw_app_voice_request_t *request)
{
    if (!h || !request || !request->execution || !request->stop_requested || !request->complete || !request->arguments) {
        return ESP_ERR_INVALID_ARG;
    }
    const claw_execution_context_t *host = request->execution;
    if (host->source != CLAW_EXECUTION_MCP || !host->principal || strcmp(host->principal, "xiaozhi") ||
            !host->session_id || host->session_id > UINT32_MAX || host->event_hops) {
        return ESP_ERR_NOT_ALLOWED;
    }
    if (atomic_exchange(&h->voice_busy, true)) {
        return CLAW_LUA_ERR_BUSY;
    }
    const claw_task_config_t config = {
        .name = "app_voice", .priority = APP_VOICE_PRIORITY, .stack_size = APP_VOICE_STACK_BYTES,
        .core_id = tskNO_AFFINITY, .stack_policy = CLAW_TASK_STACK_PREFER_PSRAM
    };
    voice_work_t *work = malloc(sizeof(*work));
    if (work) {
        *work = (voice_work_t) {
            .service = h, .request = *request
        };
        if (claw_task_create(&config, voice_worker, work, NULL) == pdPASS) {
            return ESP_OK;
        }
        free(work);
    }
    atomic_store(&h->voice_busy, false);
    return ESP_ERR_NO_MEM;
}
