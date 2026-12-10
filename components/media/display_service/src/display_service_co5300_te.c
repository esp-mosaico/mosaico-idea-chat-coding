/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "display_service_co5300_te.h"

#include <stdint.h>
#include "driver/gpio.h"
#include "driver/pulse_cnt.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "co5300_raw_te";

#define CO5300_TE_MIN_PERIOD_US 12000
#define CO5300_TE_MAX_PERIOD_US 25000
#define CO5300_TE_TIMEOUT_US 100000
// The board's measured vertical blanking is about 540 us.
#define CO5300_TE_MAX_BLANK_US 750
#define CO5300_TE_SCAN_GUARD_US 600
// Budget below the observed throughput at 40 MHz, with extra time for LCD commands.
#define CO5300_RAW_BYTES_PER_US 12
#define CO5300_RAW_COMMAND_BUDGET_US 250

typedef struct {
    int64_t edge_us;
    int64_t period_us;
} co5300_te_sample_t;

struct display_service_co5300_te {
    pcnt_unit_handle_t unit;
    pcnt_channel_handle_t channel;
    SemaphoreHandle_t edge_ready;
    portMUX_TYPE lock;
    co5300_te_sample_t sample; // Element access is shared with the ISR.
    co5300_te_sample_t frame;  // RAW presenter only, under the display service's RAW mutex.
    int height;
    bool enabled;
    bool started;
};

static bool IRAM_ATTR co5300_te_on_edge(pcnt_unit_handle_t unit, const pcnt_watch_event_data_t *event, void *arg)
{
    (void)unit;
    (void)event;
    display_service_co5300_te_t te = arg;
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL_ISR(&te->lock);
    const int64_t period = now - te->sample.edge_us;
    te->sample.period_us = period >= CO5300_TE_MIN_PERIOD_US && period <= CO5300_TE_MAX_PERIOD_US ? period : 0;
    te->sample.edge_us = now;
    portEXIT_CRITICAL_ISR(&te->lock);
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(te->edge_ready, &wake);
    return wake == pdTRUE;
}

esp_err_t display_service_co5300_te_create(int gpio, int height, display_service_co5300_te_t *out)
{
    esp_err_t ret;
    display_service_co5300_te_t te = heap_caps_calloc(1, sizeof(*te), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(te != NULL, ESP_ERR_NO_MEM, TAG, "allocate RAW TE state");
    te->lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    te->height = height;
    te->edge_ready = xSemaphoreCreateBinary();
    ESP_GOTO_ON_FALSE(te->edge_ready != NULL, ESP_ERR_NO_MEM, fail, TAG, "allocate RAW TE semaphore");

    // Route the panel's TE output through the input matrix to the counter.
    const pcnt_unit_config_t unit = {.low_limit = -1, .high_limit = 1};
    const pcnt_chan_config_t channel = {.edge_gpio_num = gpio, .level_gpio_num = -1};
    const pcnt_event_callbacks_t callbacks = {.on_reach = co5300_te_on_edge};
    ESP_GOTO_ON_ERROR(pcnt_new_unit(&unit, &te->unit), fail, TAG, "create TE counter");
    ESP_GOTO_ON_ERROR(pcnt_new_channel(te->unit, &channel, &te->channel), fail, TAG, "connect TE input");
    ESP_GOTO_ON_ERROR(gpio_set_pull_mode(gpio, GPIO_PULLUP_ONLY), fail, TAG, "configure TE input pull-up");
    ESP_GOTO_ON_ERROR(pcnt_channel_set_edge_action(te->channel, PCNT_CHANNEL_EDGE_ACTION_HOLD,
                                                   PCNT_CHANNEL_EDGE_ACTION_INCREASE), fail, TAG, "select TE falling edge");
    ESP_GOTO_ON_ERROR(pcnt_unit_add_watch_point(te->unit, unit.high_limit), fail, TAG, "watch TE edges");
    ESP_GOTO_ON_ERROR(pcnt_unit_register_event_callbacks(te->unit, &callbacks, te), fail, TAG, "register TE callback");
    ESP_GOTO_ON_ERROR(pcnt_unit_enable(te->unit), fail, TAG, "enable TE counter");
    te->enabled = true;
    ESP_GOTO_ON_ERROR(pcnt_unit_clear_count(te->unit), fail, TAG, "clear TE counter");
    ESP_GOTO_ON_ERROR(pcnt_unit_start(te->unit), fail, TAG, "start TE counter");
    te->started = true;
    *out = te;
    ESP_LOGI(TAG, "RAW scan synchronization enabled on GPIO%d", gpio);
    return ESP_OK;

fail:
    display_service_co5300_te_delete(te);
    return ret;
}

void display_service_co5300_te_delete(display_service_co5300_te_t te)
{
    if (te == NULL) {
        return;
    }
    if (te->started) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(pcnt_unit_stop(te->unit));
    }
    if (te->enabled) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(pcnt_unit_disable(te->unit));
    }
    if (te->channel) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(pcnt_del_channel(te->channel));
    }
    if (te->unit) {
        esp_err_t err = pcnt_del_unit(te->unit);
        if (err != ESP_OK) {
            // An interrupt may still reference the callback context.
            ESP_LOGE(TAG, "delete TE counter failed: %s", esp_err_to_name(err));
            return;
        }
    }
    if (te->edge_ready) {
        vSemaphoreDelete(te->edge_ready);
    }
    heap_caps_free(te);
}

void display_service_co5300_te_begin_frame(display_service_co5300_te_t te)
{
    te->frame = (co5300_te_sample_t) {
        0
    };
}

esp_err_t display_service_co5300_te_wait(display_service_co5300_te_t te, int y_start, int y_end, size_t bytes)
{
    const int64_t tx_us = (bytes + CO5300_RAW_BYTES_PER_US - 1) / CO5300_RAW_BYTES_PER_US +
                          CO5300_RAW_COMMAND_BUDGET_US;
    const int64_t timeout = esp_timer_get_time() + CO5300_TE_TIMEOUT_US;
    while (esp_timer_get_time() < timeout) {
        portENTER_CRITICAL(&te->lock);
        co5300_te_sample_t sample = te->sample;
        portEXIT_CRITICAL(&te->lock);
        const int64_t now = esp_timer_get_time();
        if (sample.period_us != 0 && now - sample.edge_us < CO5300_TE_MAX_PERIOD_US) {
            if (te->frame.edge_us == 0) {
                te->frame = sample;
            }
            const int64_t period = te->frame.period_us;
            // Falling TE marks the end of blanking. Write after the last row has
            // been read and finish before the next scan reaches the first row.
            const int64_t first = te->frame.edge_us + y_end * period / te->height + CO5300_TE_SCAN_GUARD_US;
            const int64_t last = te->frame.edge_us + period +
                                 y_start * (period - CO5300_TE_MAX_BLANK_US) / te->height - CO5300_TE_SCAN_GUARD_US;
            if (now < first && first + tx_us <= last) {
                vTaskDelay(1);
                continue;
            }
            if (now >= first && now + tx_us <= last) {
                return ESP_OK;
            }
            if (sample.edge_us > te->frame.edge_us) {
                te->frame = sample;
                continue;
            }
        }
        (void)xSemaphoreTake(te->edge_ready, pdMS_TO_TICKS(CO5300_TE_MAX_PERIOD_US / 1000));
    }
    ESP_LOGW(TAG, "timed out waiting for a RAW scan window");
    return ESP_ERR_TIMEOUT;
}
