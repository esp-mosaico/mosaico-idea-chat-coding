/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sdkconfig.h"
#if CONFIG_ESP_BOARD_ESP_MOSAICO
#include "app_education.h"
#include <inttypes.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "claw_task.h"
#include "esp_log.h"
#include "mosaico_edu.h"

// The hub can select a slot, never an executable. Only a child of this flow returns to the hub.
typedef struct {
    app_runtime_handle_t runtime;
    claw_app_service_handle_t apps;
    claw_lua_job_id_t previous;
    mosaico_module_mgr_slot_t slot;
    uint32_t generation;
    bool open, automatic, failed;
    mosaico_module_mgr_info_t info;
} transition_t;

#define TRANSITION_STACK 6144
#define RELEASE_RETRIES 10
#define RELEASE_DELAY_MS 20
#define RESULT_LIMIT 192

static esp_err_t submit(transition_t *t, const char *id, const char *args)
{
    claw_lua_job_id_t job;
    // The VM is gone when on_complete runs, but its executor releases the exclusive key just afterwards.
    for (unsigned i = 0; i < RELEASE_RETRIES; ++i) {
        esp_err_t err = claw_app_service_start_next(t->apps, t->previous, id, args, job);
        if (err != CLAW_LUA_ERR_BUSY) {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(RELEASE_DELAY_MS));
    }
    return CLAW_LUA_ERR_BUSY;
}

static void transition_task(void *arg)
{
    transition_t *t = arg;
    const char *automatic = t->automatic ? "true" : "false";
    char args[112];
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (t->open) {
        if (mosaico_module_mgr_get_info(t->slot, &t->info) == ESP_OK && t->generation == t->info.generation &&
                t->info.owner_state == MOSAICO_MODULE_OWNER_FREE) {
            const char *target = mosaico_edu_app(&t->info);
            if (target) {
                snprintf(args, sizeof(args), "{\"slot\":\"%s\",\"generation\":%" PRIu32 ",\"automatic\":%s}",
                         mosaico_module_mgr_slot_to_name(t->slot), t->generation, automatic);
                err = submit(t, target, args);
            }
        }
        t->failed = err != ESP_OK;
    }
    if (!t->open || t->failed) {
        snprintf(args, sizeof(args), "{\"resume\":true,\"automatic\":%s,\"failed\":%s}",
                 automatic, t->failed ? "true" : "false");
        err = submit(t, MOSAICO_EDU_HUB, args);
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW("education", "Transition failed: %s", esp_err_to_name(err));
    }
    app_runtime_release(t->runtime);
    free(t);
    claw_task_delete(NULL);
}

void app_education_exit(const char *job, bool hub, claw_lua_job_status_t status, const char *json, void *ctx)
{
    cJSON *result = json && strlen(json) <= RESULT_LIMIT ? cJSON_Parse(json) : NULL;
    const char *slot = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(result, "slot"));
    const cJSON *generation = cJSON_GetObjectItemCaseSensitive(result, "generation");
    if (hub && (status != CLAW_LUA_JOB_DONE || !slot || (strcmp(slot, "left") && strcmp(slot, "right")) ||
                !cJSON_IsNumber(generation) || !(generation->valuedouble >= 0 && generation->valuedouble <= UINT32_MAX) ||
                generation->valuedouble != (uint32_t)generation->valuedouble)) {
        cJSON_Delete(result);
        return;
    }
    transition_t *t = calloc(1, sizeof(*t));
    if (t) {
        t->runtime = ctx;
        t->apps = app_runtime_acquire_apps(ctx);
        t->open = hub;
        t->automatic = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(result, "automatic"));
        t->failed = status != CLAW_LUA_JOB_DONE || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(result, "failed"));
        strlcpy(t->previous, job, sizeof(t->previous));
        if (hub) {
            t->slot = !strcmp(slot, "left") ? MOSAICO_MODULE_MGR_SLOT_LEFT : MOSAICO_MODULE_MGR_SLOT_RIGHT;
            t->generation = (uint32_t)generation->valuedouble;
        }
    }
    cJSON_Delete(result);
    static const claw_task_config_t config = {
        .name = "edu_switch", .stack_size = TRANSITION_STACK, .priority = tskIDLE_PRIORITY + 2,
        .core_id = tskNO_AFFINITY, .stack_policy = CLAW_TASK_STACK_PREFER_PSRAM,
    };
    if (!t || !t->apps || claw_task_create(&config, transition_task, t, NULL) != pdPASS) {
        if (t && t->apps) {
            app_runtime_release(ctx);
        }
        free(t);
        ESP_LOGW("education", "Could not schedule transition");
    }
}
#endif
