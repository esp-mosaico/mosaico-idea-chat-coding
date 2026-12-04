/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "system_ui_private.h"

#if CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT
#include <stdlib.h>

#include "devices/dev_button/dev_button.h"
#include "esp_board_manager.h"
#include "esp_log.h"
#include "esp_timer.h"

#define VOICE_KEY_DEVICE "button_ai"

struct system_ui_voice_key {
    button_handle_t button;
    QueueHandle_t queue;
    system_ui_work_event_t event;
    SemaphoreHandle_t done;
    esp_timer_handle_t teardown;
    esp_err_t result;
    bool registered;
    bool releasing;
};

static void single_click(void *button, void *arg)
{
    (void)button;
    system_ui_voice_key_handle_t key = arg;
    // ESP timer context: never take the display lock or call the service.
    if (xQueueSend(key->queue, &key->event, 0) != pdTRUE) {
        ESP_EARLY_LOGW(SYSTEM_UI_TAG, "AI key queue full");
    }
}

// Serialize removal and driver destruction with the button driver's ESP timer
// scan. The UI retains the queue and callback context until this completes.
static void release_key(void *arg)
{
    system_ui_voice_key_handle_t key = arg;
    key->result = ESP_OK;
    if (key->registered) {
        key->result = iot_button_unregister_cb(key->button, BUTTON_SINGLE_CLICK, NULL);
        if (key->result == ESP_OK) {
            key->registered = false;
        }
    }
    if (key->result == ESP_OK) {
        key->result = esp_board_manager_deinit_device_by_name(VOICE_KEY_DEVICE);
    }
    xSemaphoreGive(key->done);
}

esp_err_t system_ui_voice_key_deinit(uint32_t timeout_ms)
{
    system_ui_voice_key_handle_t key = s_ui.voice_key;
    if (!key) {
        return ESP_OK;
    }
    if (!key->releasing) {
        esp_err_t err = esp_timer_start_once(key->teardown, 1);
        if (err != ESP_OK) {
            return err;
        }
        key->releasing = true;
    }
    if (!xSemaphoreTake(key->done, pdMS_TO_TICKS(timeout_ms))) {
        return ESP_ERR_TIMEOUT;
    }
    if (key->result != ESP_OK) {
        key->releasing = false;
        return key->result;
    }
    esp_err_t err = esp_timer_delete(key->teardown);
    if (err != ESP_OK) {
        xSemaphoreGive(key->done);
        return err;
    }
    vSemaphoreDelete(key->done);
    free(key);
    s_ui.voice_key = NULL;
    return ESP_OK;
}

esp_err_t system_ui_voice_key_init(void)
{
    if (s_ui.voice_key || !esp_board_manager_check_name(VOICE_KEY_DEVICE)) {
        return ESP_OK;
    }
    system_ui_voice_key_handle_t key = calloc(1, sizeof(*key));
    if (!key) {
        return ESP_ERR_NO_MEM;
    }
    key->queue = s_ui.event_queue;
    key->event.type = SYSTEM_UI_WORK_EVENT_VOICE_KEY;
    key->event.generation = s_ui.generation;
    key->done = xSemaphoreCreateBinary();
    if (!key->done) {
        free(key);
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t timer = {.callback = release_key, .arg = key, .name = "voice_key"};
    esp_err_t err = esp_timer_create(&timer, &key->teardown);
    if (err == ESP_OK) {
        err = esp_board_manager_init_device_by_name(VOICE_KEY_DEVICE);
    }
    if (err != ESP_OK) {
        if (key->teardown) {
            esp_timer_delete(key->teardown);
        }
        vSemaphoreDelete(key->done);
        free(key);
        return err;
    }
    s_ui.voice_key = key;
    dev_button_handles_t *device = NULL;
    err = esp_board_manager_get_device_handle(VOICE_KEY_DEVICE, (void **)&device);
    if (err == ESP_OK) {
        key->button = device && device->num_buttons == 1 ? device->button_handles[0] : NULL;
        if (!key->button || iot_button_count_event_cb(key->button, BUTTON_SINGLE_CLICK)) {
            err = ESP_ERR_INVALID_STATE;
        } else {
            err = iot_button_register_cb(key->button, BUTTON_SINGLE_CLICK, NULL, single_click, key);
        }
    }
    if (err != ESP_OK) {
        esp_err_t cleanup = system_ui_voice_key_deinit(SYSTEM_UI_STOP_TIMEOUT_MS);
        return cleanup == ESP_OK ? err : cleanup;
    }
    key->registered = true;
    return ESP_OK;
}
#else
esp_err_t system_ui_voice_key_init(void)
{
    return ESP_OK;
}

esp_err_t system_ui_voice_key_deinit(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return ESP_OK;
}
#endif
