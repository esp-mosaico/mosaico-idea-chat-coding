/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <stdlib.h>
#include <string.h>
#include "audio_hub.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wn_models.h"
#include "miniz.h"
#include "model_path.h"

extern const uint8_t wake_data[] asm("_binary_xiaozhi_wn_bin_start");
extern const uint8_t wake_end[] asm("_binary_xiaozhi_wn_bin_end");

typedef struct {
    const esp_wn_iface_t *iface;
    model_iface_data_t *model;
} wake_detector_t;

struct xz_wake {
    audio_capture_sub_handle_t input;
    SemaphoreHandle_t ready;
    srmodel_list_t *models;
    void *model_data; // ESP-SR borrows the unpacked weights until deinit.
    wake_detector_t detectors[XZ_WAKE_MODEL_COUNT];
    int16_t *pcm;
    size_t bytes, filled;
    uint64_t dropped;
    int64_t last_input_us;
};

// Called with the capture lock held. Inference and all hub calls stay on the worker.
static void input_ready(void *ctx)
{
    xSemaphoreGive((SemaphoreHandle_t)ctx);
}

void xz_wake_close(xz_wake_t w)
{
    if (!w) {
        return;
    }
    for (size_t i = 0; i < XZ_WAKE_MODEL_COUNT; ++i) {
        wake_detector_t *d = &w->detectors[i];
        if (d->model) {
            d->iface->destroy(d->model);
        }
    }
    if (w->models) {
        srmodel_host_deinit(w->models);
    }
    if (w->input) {
        // Synchronizes with input_ready before releasing the worker's semaphore.
        esp_err_t err = audio_capture_close_subscriber(w->input);
        if (err != ESP_OK) {
            ESP_LOGW("xiaozhi", "Close wake input: %s", esp_err_to_name(err));
        }
    }
    free(w->model_data);
    free(w->pcm);
    free(w);
}

static esp_err_t create_detectors(xz_wake_t w)
{
    for (size_t i = 0; i < XZ_WAKE_MODEL_COUNT; ++i) {
        wake_detector_t *d = &w->detectors[i];
        const char *name = w->models->model_name[i];
        if (d->model) {
            d->iface->destroy(d->model);
            d->model = NULL;
        }
        d->iface = esp_wn_handle_from_name(name);
        if (!d->iface) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        d->model = d->iface->create(name, DET_MODE_90);
        if (!d->model) {
            return ESP_ERR_NO_MEM;
        }
        int samples = d->iface->get_samp_chunksize(d->model);
        if (samples <= 0 || samples > XZ_INPUT_HZ || d->iface->get_samp_rate(d->model) != XZ_INPUT_HZ ||
                d->iface->get_channel_num(d->model) != 1) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        size_t bytes = samples * sizeof(*w->pcm);
        if (w->bytes && w->bytes != bytes) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        w->bytes = bytes;
    }
    return ESP_OK;
}

static esp_err_t load_models(xz_wake_t w)
{
    // The SYSTEM slot serializes detectors. Never replace another ESP-SR user's registry.
    if (get_static_srmodels()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t size;
    memcpy(&size, wake_data, sizeof(size));
    w->model_data = heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
    if (!w->model_data) {
        return ESP_ERR_NO_MEM;
    }
    const uint8_t *src = wake_data + sizeof(size);
    if (tinfl_decompress_mem_to_mem(w->model_data, size, src, wake_end - src, TINFL_FLAG_PARSE_ZLIB_HEADER) != size) {
        return ESP_ERR_INVALID_SIZE;
    }
    w->models = srmodel_load(w->model_data);
    if (!w->models) {
        return ESP_ERR_NO_MEM;
    }
    if (w->models->num != XZ_WAKE_MODEL_COUNT) {
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t err = create_detectors(w);
    if (err != ESP_OK) {
        return err;
    }
    w->pcm = malloc(w->bytes);
    return w->pcm ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t discard_buffered_input(xz_wake_t w)
{
    w->filled = 0;
    w->last_input_us = esp_timer_get_time();
    esp_err_t err = audio_capture_sub_get_dropped_bytes(w->input, &w->dropped);
    return err == ESP_OK ? audio_capture_sub_flush(w->input) : err;
}

esp_err_t xz_wake_open(SemaphoreHandle_t ready, xz_wake_t *out)
{
    *out = NULL;
    audio_capture_handle_t hub;
    esp_err_t err = audio_hub_get_capture(&hub);
    if (err != ESP_OK) {
        return err;
    }
    xz_wake_t w = calloc(1, sizeof(*w));
    if (!w) {
        return ESP_ERR_NO_MEM;
    }
    w->ready = ready;
    const audio_capture_sub_format_t format = {.sample_rate = XZ_INPUT_HZ, .channels = 1, .bits = 16};
    err = audio_capture_open_subscriber(hub, AUDIO_CAPTURE_SUB_SYSTEM, &format, "xiaozhi_wake", &w->input);
    if (err == ESP_OK) {
        err = load_models(w);
    }
    if (err == ESP_OK) {
        // Ignore samples accumulated while initializing the model.
        err = discard_buffered_input(w);
    }
    if (err == ESP_OK) {
        err = audio_capture_sub_register_ready_cb(w->input, input_ready, ready);
    }
    if (err != ESP_OK) {
        xz_wake_close(w);
        return err;
    }
    *out = w;
    return ESP_OK;
}

esp_err_t xz_wake_poll(xz_wake_t w, bool *detected)
{
    *detected = false;
    size_t n = audio_capture_sub_read(w->input, (uint8_t *)w->pcm + w->filled, w->bytes - w->filled, 0);
    int64_t now = esp_timer_get_time();
    if (!n) {
        return now - w->last_input_us > XZ_IO_MS * 1000 ? ESP_ERR_TIMEOUT : ESP_OK;
    }
    w->last_input_us = now;
    uint64_t dropped;
    esp_err_t err = audio_capture_sub_get_dropped_bytes(w->input, &dropped);
    if (err != ESP_OK) {
        return err;
    }
    if (dropped != w->dropped) {
        // Reset all model histories together after a gap in the shared PCM stream.
        err = create_detectors(w);
        return err == ESP_OK ? discard_buffered_input(w) : err;
    }
    w->filled += n;
    if (w->filled == w->bytes) {
        w->filled = 0;
        for (size_t i = 0; i < XZ_WAKE_MODEL_COUNT; ++i) {
            wake_detector_t *d = &w->detectors[i];
            if (d->iface->detect(d->model, w->pcm) == WAKENET_DETECTED) {
                *detected = true;
                break;
            }
        }
    }
    // One audio frame per pass leaves time for control packets and manual starts.
    if (audio_capture_sub_available(w->input)) {
        xSemaphoreGive(w->ready);
    }
    return ESP_OK;
}
