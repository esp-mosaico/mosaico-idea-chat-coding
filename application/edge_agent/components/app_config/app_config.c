/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "app_config_priv.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "claw_task.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#if CONFIG_LLM_TRIAL_ENABLE
#include "llm_settings.h"
#endif

#define CONFIG_PROVIDER_LIMIT 16
#define CONFIG_TASK_STACK 6144
#define CONFIG_JOB_DELAY_MS 150
#define CONFIG_DELETE_POLL_MS 10
typedef enum { CONFIG_APPLIED, CONFIG_APPLYING, CONFIG_SAVED, CONFIG_RESTART, CONFIG_FAILED, CONFIG_UNAVAILABLE } config_state_t;
typedef struct {
    uint32_t revision, active;
    config_state_t state;
    esp_err_t error;
    bool retrying;
    app_config_apply_fn apply, restore;
    void *apply_ctx;
} provider_state_t;
typedef struct {
    app_config_handle_t owner;
    cJSON *patch;
    uint32_t id;
} config_job_t;
struct app_config_t {
    settings_store_handle_t store;
    SemaphoreHandle_t mutex;
    app_config_options_t options;
    provider_state_t providers[CONFIG_PROVIDER_LIMIT];
    uint32_t operation, operation_components;
    esp_err_t operation_error;
    char message[128];
    bool busy, runtime_ready, booting;
    atomic_bool stopping, exited;
};
static const char *const state_names[] = {"applied", "applying", "saved", "requires_restart", "failed", "unavailable"};

static void lock(app_config_handle_t handle)
{
    xSemaphoreTake(handle->mutex, portMAX_DELAY);
}

static void unlock(app_config_handle_t handle)
{
    xSemaphoreGive(handle->mutex);
}

static int provider_index(const char *id)
{
    for (size_t i = 0; id && i < app_config_provider_count; ++i) {
        if (!strcmp(app_config_providers[i].schema->id, id)) {
            return (int)i;
        }
    }
    return -1;
}

static bool csv_has(const char *csv, const char *word)
{
    if (!csv) {
        return false;
    }
    size_t length = strlen(word);
    while (*csv) {
        while (*csv == ',' || *csv == ' ') {
            ++csv;
        }
        const char *end = strchr(csv, ',');
        if (!end) {
            end = csv + strlen(csv);
        }
        const char *trim = end;
        while (trim > csv && trim[-1] == ' ') {
            --trim;
        }
        if ((size_t)(trim - csv) == length && !memcmp(csv, word, length)) {
            return true;
        }
        csv = *end ? end + 1 : end;
    }
    return false;
}

static esp_err_t load_value(app_config_handle_t handle, size_t index, void *out, uint32_t *revision)
{
    const settings_schema_t *schema = app_config_providers[index].schema;
    esp_err_t err = settings_schema_load(handle->store, schema, out, revision);
#if CONFIG_LLM_TRIAL_ENABLE
    // Old records without a provider keep the schema's static fallback.
    if (err == ESP_OK && schema == &llm_settings_schema && *revision == 0) {
        llm_settings_select_trial(out);
    }
#endif
    return err;
}

esp_err_t app_config_read(app_config_handle_t handle, const char *component, void *out, size_t size)
{
    int index = provider_index(component);
    if (!handle || index < 0 || !out || size != app_config_providers[index].schema->size) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t revision;
    lock(handle);
    esp_err_t err = load_value(handle, index, out, &revision);
    unlock(handle);
    return err;
}

esp_err_t app_config_bind(app_config_handle_t handle, const char *component, app_config_apply_fn apply, void *ctx)
{
    return app_config_bind_with_rollback(handle, component, apply, apply, ctx);
}

esp_err_t app_config_bind_with_rollback(app_config_handle_t handle, const char *component, app_config_apply_fn apply,
                                        app_config_apply_fn restore, void *ctx)
{
    int index = provider_index(component);
    if (!handle || index < 0 || (apply && !restore)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock(handle);
    handle->providers[index].apply = apply;
    handle->providers[index].restore = restore;
    handle->providers[index].apply_ctx = ctx;
    unlock(handle);
    return ESP_OK;
}

esp_err_t app_config_set_runtime_ready(app_config_handle_t handle, bool ready)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    lock(handle);
    handle->runtime_ready = ready;
    handle->booting = false;
    for (size_t i = 0; i < app_config_provider_count; ++i) {
        const app_config_provider_t *provider = &app_config_providers[i];
        provider_state_t *state = &handle->providers[i];
        if (state->error != ESP_OK) {
            continue;
        }
        bool registered = !provider->runtime || state->apply;
        bool active = provider->available && (!(provider->runtime || provider->restart) || ready) && registered;
        state->state = !provider->available ? CONFIG_UNAVAILABLE : active ? CONFIG_APPLIED : ready && !registered ? CONFIG_SAVED : CONFIG_RESTART;
        if (active) {
            state->active = state->revision;
        }
    }
    unlock(handle);
    return ESP_OK;
}

static bool matches(const app_config_provider_t *provider, const char *groups, const char *fields)
{
    if (!groups && !fields) {
        return true;
    }
    if (groups && (csv_has(groups, provider->group) || csv_has(groups, provider->schema->id))) {
        return true;
    }
    for (size_t i = 0; fields && i < provider->schema->field_count; ++i) {
        if (csv_has(fields, provider->schema->fields[i].name)) {
            return true;
        }
    }
    return false;
}

static esp_err_t add_metadata(app_config_handle_t handle, cJSON *root, uint32_t selected)
{
    cJSON *meta = cJSON_AddObjectToObject(root, "_meta");
    cJSON *providers = meta ? cJSON_AddArrayToObject(meta, "providers") : NULL;
    if (!providers || (handle->busy && (selected & handle->operation_components) &&
                       !cJSON_AddNumberToObject(meta, "pending_operation_id", handle->operation))) {
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < app_config_provider_count; ++i) {
        const app_config_provider_t *provider = &app_config_providers[i];
        if (!(selected & (1U << i))) {
            continue;
        }
        const provider_state_t *state = &handle->providers[i];
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddItemToArray(providers, item)) {
            cJSON_Delete(item);
            return ESP_ERR_NO_MEM;
        }
        if (!cJSON_AddStringToObject(item, "id", provider->schema->id) ||
                !cJSON_AddStringToObject(item, "group", provider->group) ||
                !cJSON_AddBoolToObject(item, "available", provider->available) ||
                !cJSON_AddStringToObject(item, "apply_mode", provider->restart ? "restart" : "runtime") ||
                !cJSON_AddNumberToObject(item, "revision", state->revision) ||
                !cJSON_AddNumberToObject(item, "active_revision", state->active) ||
                (state->retrying && !cJSON_AddBoolToObject(item, "retrying", true)) ||
                !cJSON_AddStringToObject(item, "state", state_names[state->state]) ||
                !cJSON_AddStringToObject(item, "error", state->error == ESP_OK ? "" : esp_err_to_name(state->error))) {
            return ESP_ERR_NO_MEM;
        }
        cJSON *names = cJSON_AddArrayToObject(item, "fields");
        if (!names) {
            return ESP_ERR_NO_MEM;
        }
        for (size_t j = 0; j < provider->schema->field_count; ++j) {
            cJSON *name = cJSON_CreateString(provider->schema->fields[j].name);
            if (!name || !cJSON_AddItemToArray(names, name)) {
                cJSON_Delete(name);
                return ESP_ERR_NO_MEM;
            }
        }
    }
    return ESP_OK;
}

esp_err_t app_config_get_json(app_config_handle_t handle, const char *groups, const char *fields, cJSON **out)
{
    if (!handle || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    uint32_t selected = 0;
    lock(handle);
    for (size_t i = 0; err == ESP_OK && i < app_config_provider_count; ++i) {
        const app_config_provider_t *provider = &app_config_providers[i];
        if (!matches(provider, groups, fields)) {
            continue;
        }
        selected |= 1U << i;
        void *value = malloc(provider->schema->size);
        if (!value) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        uint32_t revision;
        err = load_value(handle, i, value, &revision);
        // A late DHCP lease can activate the committed revision after the operation finished.
        // Only confirm the exact saved settings. Keep any subsequent switch failure visible.
        provider_state_t *state = &handle->providers[i];
        if (err == ESP_OK && provider->schema == &wifi_settings_schema && state->state == CONFIG_FAILED &&
                state->active != revision && state->revision == revision && state->apply && handle->options.wifi_active &&
                handle->options.wifi_active(value, state->apply_ctx)) {
            state->active = revision;
            if (state->retrying) {
                state->retrying = false;
                state->state = CONFIG_APPLIED;
                state->error = ESP_OK;
            }
        }
        if (err != ESP_OK && err != ESP_ERR_NO_MEM) {
            state->retrying = false;
            handle->providers[i].state = CONFIG_FAILED;
            handle->providers[i].error = err;
            err = ESP_OK; // Keep other components and the repair form available.
        }
        if (err == ESP_OK) {
            for (size_t j = 0; j < provider->schema->field_count; ++j) {
                const settings_field_t *field = &provider->schema->fields[j];
                if (fields && !groups && !csv_has(fields, field->name)) {
                    continue;
                }
                const char *text = (char *)value + field->offset;
                if ((field->flags & SETTINGS_SECRET) && text[0]) {
                    text = "********";
                }
                if (!cJSON_AddStringToObject(root, field->name, text)) {
                    err = ESP_ERR_NO_MEM;
                    break;
                }
            }
        }
        free(value);
    }
    if (err == ESP_OK) {
        err = add_metadata(handle, root, selected);
    }
    unlock(handle);
    if (err != ESP_OK) {
        cJSON_Delete(root);
        return err;
    }
    *out = root;
    return ESP_OK;
}

static cJSON *component_patch(const settings_schema_t *schema, const cJSON *patch)
{
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        return NULL;
    }
    const cJSON *item;
    cJSON_ArrayForEach(item, patch) {
        if (!settings_schema_find(schema, item->string)) {
            continue;
        }
        cJSON *copy = cJSON_Duplicate(item, false);
        if (!copy || !cJSON_AddItemToObject(result, item->string, copy)) {
            cJSON_Delete(copy);
            cJSON_Delete(result);
            return NULL;
        }
    }
    return result;
}

static bool touches(const settings_schema_t *schema, const cJSON *patch)
{
    for (size_t i = 0; i < schema->field_count; ++i) {
        if (cJSON_HasObjectItem(patch, schema->fields[i].name)) {
            return true;
        }
    }
    return false;
}

static bool patch_repairs(app_config_handle_t handle, const settings_schema_t *schema, const cJSON *patch)
{
    char *record = NULL;
    esp_err_t stored = settings_store_read_record(handle->store, schema->record_key, &record);
    free(record);
    if (stored == ESP_ERR_NOT_FOUND) {
        return false;
    }
    for (size_t i = 0; i < schema->field_count; ++i) {
        if (!cJSON_HasObjectItem(patch, schema->fields[i].name)) {
            return false;
        }
    }
    return stored == ESP_OK || stored == ESP_ERR_NVS_TYPE_MISMATCH || stored == ESP_ERR_INVALID_SIZE;
}

static esp_err_t validate_patch(app_config_handle_t handle, cJSON *patch, const char **message)
{
    if (!cJSON_IsObject(patch) || !patch->child) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    const cJSON *item;
    cJSON_ArrayForEach(item, patch) {
        bool known = !strcmp(item->string, "_revisions");
        for (size_t i = 0; !known && i < app_config_provider_count; ++i) {
            known = settings_schema_find(app_config_providers[i].schema, item->string) != NULL;
        }
        if (!known) {
            if (message) {
                *message = "Unknown configuration field";
            } return ESP_ERR_INVALID_ARG;
        }
        for (const cJSON *previous = patch->child; previous != item; previous = previous->next) {
            if (!strcmp(previous->string, item->string)) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }
    const cJSON *revisions = cJSON_GetObjectItemCaseSensitive(patch, "_revisions");
    if (revisions && !cJSON_IsObject(revisions)) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON_ArrayForEach(item, revisions) {
        if (provider_index(item->string) < 0 || !cJSON_IsNumber(item) || item->valuedouble < 0 ||
                item->valuedouble > UINT32_MAX || item->valuedouble != (uint32_t)item->valuedouble) {
            return ESP_ERR_INVALID_ARG;
        }
        for (const cJSON *previous = revisions->child; previous != item; previous = previous->next) {
            if (!strcmp(previous->string, item->string)) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }
    size_t touched = 0;
    for (size_t i = 0; i < app_config_provider_count; ++i) {
        const settings_schema_t *schema = app_config_providers[i].schema;
        if (!touches(schema, patch)) {
            continue;
        }
        ++touched;
        void *value = malloc(schema->size);
        cJSON *partial = component_patch(schema, patch);
        if (!value || !partial) {
            free(value);
            cJSON_Delete(partial);
            return ESP_ERR_NO_MEM;
        }
        uint32_t revision;
        err = load_value(handle, i, value, &revision);
        if (err != ESP_OK && err != ESP_ERR_NO_MEM && patch_repairs(handle, schema, partial)) {
            err = ESP_OK;
        }
        const cJSON *expected = cJSON_GetObjectItemCaseSensitive(revisions, schema->id);
        if (err == ESP_OK && revisions &&
                (!cJSON_IsNumber(expected) || expected->valuedouble != revision)) {
            if (message) {
                *message = "Configuration changed; reload this component before saving";
            }
            err = ESP_ERR_INVALID_STATE;
        }
        if (err == ESP_OK) {
            err = settings_schema_patch(schema, value, partial, message);
        }
        free(value);
        cJSON_Delete(partial);
        if (err != ESP_OK) {
            return err;
        }
        if (revision == UINT32_MAX) {
            return ESP_ERR_INVALID_STATE;
        }
    }
    return touched ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t apply_component(app_config_handle_t handle, size_t index, const config_job_t *job)
{
    const app_config_provider_t *provider = &app_config_providers[index];
    const settings_schema_t *schema = provider->schema;
    void *previous = malloc(schema->size), *next = malloc(schema->size);
    cJSON *partial = component_patch(schema, job->patch);
    if (!previous || !next || !partial) {
        free(previous);
        free(next);
        cJSON_Delete(partial);
        return ESP_ERR_NO_MEM;
    }
    uint32_t revision;
    char *old_record = NULL;
    bool retrying = false;
    lock(handle);
    esp_err_t err = settings_store_read_record(handle->store, schema->record_key, &old_record);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        unlock(handle);
        goto cleanup;
    }
    err = load_value(handle, index, previous, &revision);
    bool repairing = err != ESP_OK;
    if (repairing && err != ESP_ERR_NO_MEM && patch_repairs(handle, schema, partial)) {
        err = ESP_OK;
    }
    bool had_error = handle->providers[index].error != ESP_OK;
    unlock(handle);
    if (err != ESP_OK) {
        goto cleanup;
    }
    memcpy(next, previous, schema->size);
    err = settings_schema_patch(schema, next, partial, NULL);
    if (err != ESP_OK) {
        goto cleanup;
    }
    bool changed = repairing || memcmp(previous, next, schema->size) != 0;
    if (!changed && !had_error) {
        goto cleanup;
    }
    lock(handle);
    bool runtime_ready = handle->runtime_ready;
    handle->providers[index].state = CONFIG_APPLYING;
    handle->providers[index].retrying = false;
    app_config_apply_fn apply = handle->providers[index].apply;
    app_config_apply_fn restore = handle->providers[index].restore;
    void *apply_ctx = handle->providers[index].apply_ctx;
    unlock(handle);
    bool registered = apply != NULL;
    bool hot = registered && !repairing && provider->available && !provider->restart &&
               (!provider->runtime || runtime_ready);
    // A first network has no fallback. Commit it before the radio can move the portal to a new channel.
    bool enroll = hot && schema == &wifi_settings_schema && !((wifi_settings_t *)previous)->wifi_ssid[0] &&
                  ((wifi_settings_t *)next)->wifi_ssid[0];
    if (enroll) {
        lock(handle);
        err = settings_schema_save(handle->store, schema, next, revision + 1);
        if (err == ESP_OK) {
            handle->providers[index].revision = revision + 1;
        }
        unlock(handle);
        if (err != ESP_OK) {
            goto restore_record;
        }
    }
    if (hot) {
        err = apply(next, previous, apply_ctx);
        if (err == ESP_ERR_NOT_SUPPORTED) {
            hot = false;
            registered = false;
            err = ESP_OK;
        } else if (err != ESP_OK) {
            retrying = enroll;
            if (!enroll && restore(previous, next, apply_ctx) != ESP_OK && handle->options.on_inconsistent) {
                handle->options.on_inconsistent(schema->id, handle->options.ctx);
            }
            goto cleanup;
        }
    }
    lock(handle);
    err = changed && !enroll ? settings_schema_save(handle->store, schema, next, revision + 1) : ESP_OK;
    if (err == ESP_OK) {
        handle->providers[index].revision = revision + (changed ? 1 : 0);
        if (hot) {
            handle->providers[index].active = handle->providers[index].revision;
        }
        handle->providers[index].state = !provider->available ? CONFIG_UNAVAILABLE : hot ? CONFIG_APPLIED : runtime_ready && !registered ? CONFIG_SAVED : CONFIG_RESTART;
        handle->providers[index].error = ESP_OK;
    }
    unlock(handle);
    if (err == ESP_OK) {
        goto cleanup;
    }
    if (hot && restore(previous, next, apply_ctx) != ESP_OK && handle->options.on_inconsistent) {
        handle->options.on_inconsistent(schema->id, handle->options.ctx);
    }
restore_record: {
        // Reinstall the old complete value even if commit failure made durability uncertain.
        lock(handle);
        esp_err_t restored = old_record ? settings_store_write_record(handle->store, schema->record_key, old_record) :
                             settings_store_erase_record(handle->store, schema->record_key);
        unlock(handle);
        if (restored != ESP_OK && handle->options.on_inconsistent) {
            handle->options.on_inconsistent(schema->id, handle->options.ctx);
        }
        goto cleanup;
    }
cleanup:
    if (err != ESP_OK) {
        lock(handle);
        handle->providers[index].retrying = retrying;
        handle->providers[index].state = CONFIG_FAILED;
        handle->providers[index].error = err;
        unlock(handle);
    }
    free(old_record); free(previous); free(next); cJSON_Delete(partial);
    return err;
}

static void config_worker(void *arg)
{
    config_job_t *job = arg;
    app_config_handle_t handle = job->owner;
    vTaskDelay(pdMS_TO_TICKS(CONFIG_JOB_DELAY_MS));
    esp_err_t err = ESP_OK;
    for (size_t i = 0; err == ESP_OK && i < app_config_provider_count; ++i) {
        if (touches(app_config_providers[i].schema, job->patch)) {
            err = apply_component(handle, i, job);
        }
    }
    cJSON_Delete(job->patch);
    free(job);
    lock(handle);
    handle->operation_error = err;
    snprintf(handle->message, sizeof(handle->message), "%s", err == ESP_OK ? "" : esp_err_to_name(err));
    handle->busy = false;
    unlock(handle);
    // Final access to the owner. Delete may now release it; task teardown uses no owner data.
    atomic_store(&handle->exited, true);
    claw_task_delete(NULL);
}

esp_err_t app_config_submit(app_config_handle_t handle, cJSON *patch, uint32_t *operation, const char **message)
{
    if (!handle || !operation) {
        return ESP_ERR_INVALID_ARG;
    }
    if (message) {
        *message = NULL;
    }
    lock(handle);
    esp_err_t err = handle->busy || handle->booting || !atomic_load(&handle->exited) ||
                    atomic_load(&handle->stopping) ? ESP_ERR_INVALID_STATE : validate_patch(handle, patch, message);
    config_job_t *job = err == ESP_OK ? calloc(1, sizeof(*job)) : NULL;
    if (err == ESP_OK && !job) {
        err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        job->owner = handle;
        job->id = handle->operation + 1;
        if (!job->id) {
            job->id = 1;
        }
        job->patch = patch;
        const claw_task_config_t task = {.name = "config_apply", .stack_size = CONFIG_TASK_STACK, .priority = 4,
                                         .core_id = tskNO_AFFINITY, .stack_policy = CLAW_TASK_STACK_PREFER_PSRAM
                                        };
        atomic_store(&handle->exited, false);
        if (claw_task_create(&task, config_worker, job, NULL) != pdPASS) {
            atomic_store(&handle->exited, true);
            err = ESP_ERR_NO_MEM;
        } else {
            handle->operation = job->id;
            handle->operation_components = 0;
            for (size_t i = 0; i < app_config_provider_count; ++i) {
                if (touches(app_config_providers[i].schema, patch)) {
                    handle->operation_components |= 1U << i;
                }
            }
            handle->busy = true;
            handle->operation_error = ESP_OK;
            handle->message[0] = '\0';
            *operation = job->id;
        }
    }
    if (err != ESP_OK) {
        free(job);
    }
    unlock(handle);
    return err;
}

esp_err_t app_config_operation_json(app_config_handle_t handle, uint32_t operation, cJSON **out)
{
    if (!handle || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    lock(handle);
    if (operation && operation != handle->operation) {
        unlock(handle);
        return ESP_ERR_NOT_FOUND;
    }
    cJSON *root = cJSON_CreateObject();
    esp_err_t err = root && cJSON_AddNumberToObject(root, "operation_id", handle->operation) &&
                    cJSON_AddBoolToObject(root, "done", !handle->busy) &&
                    cJSON_AddBoolToObject(root, "ok", handle->operation_error == ESP_OK) &&
                    cJSON_AddStringToObject(root, "error", handle->message) ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        err = add_metadata(handle, root, handle->operation_components);
    }
    unlock(handle);
    if (err != ESP_OK) {
        cJSON_Delete(root);
        return err;
    }
    *out = root;
    return ESP_OK;
}

esp_err_t app_config_operation_result(app_config_handle_t handle, uint32_t operation, bool *done, esp_err_t *result)
{
    if (!handle || !operation || !done || !result) {
        return ESP_ERR_INVALID_ARG;
    }
    lock(handle);
    esp_err_t err = operation == handle->operation ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (err == ESP_OK) {
        *done = !handle->busy;
        *result = handle->operation_error;
    }
    unlock(handle);
    return err;
}

esp_err_t app_config_create(const app_config_options_t *options, app_config_handle_t *out)
{
    if (!options || !out || app_config_provider_count > CONFIG_PROVIDER_LIMIT) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    app_config_handle_t handle = calloc(1, sizeof(*handle));
    if (!handle) {
        return ESP_ERR_NO_MEM;
    }
    handle->options = *options;
    atomic_init(&handle->stopping, false); atomic_init(&handle->exited, true);
    handle->booting = true;
    esp_err_t err = settings_store_create(&(settings_store_config_t) {
        .namespace_name = "app"
    }, &handle->store);
    handle->mutex = xSemaphoreCreateMutex();
    if (err == ESP_OK && !handle->mutex) {
        err = ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; err == ESP_OK && i < app_config_provider_count; ++i) {
        const app_config_provider_t *provider = &app_config_providers[i];
        void *value = malloc(provider->schema->size);
        if (!value) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        esp_err_t loaded = load_value(handle, i, value, &handle->providers[i].revision);
        free(value);
        handle->providers[i].error = loaded;
        handle->providers[i].state = loaded == ESP_OK ? CONFIG_SAVED : CONFIG_FAILED;
    }
    if (err != ESP_OK) {
        if (handle->mutex) {
            vSemaphoreDelete(handle->mutex);
        }
        if (handle->store) {
            (void)settings_store_delete(handle->store);
        }
        free(handle);
        return err;
    }
    *out = handle;
    return ESP_OK;
}

esp_err_t app_config_delete(app_config_handle_t handle, uint32_t timeout_ms)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    lock(handle);
    atomic_store(&handle->stopping, true);
    unlock(handle);
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (!atomic_load(&handle->exited)) {
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(CONFIG_DELETE_POLL_MS));
    }
    vSemaphoreDelete(handle->mutex);
    (void)settings_store_delete(handle->store);
    free(handle);
    return ESP_OK;
}
