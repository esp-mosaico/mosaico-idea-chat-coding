/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "audio_hub.h"
#include "esp_opus_dec.h"
#include "esp_opus_enc.h"
#include "xiaozhi_quiet.h"

#define OPUS_MAX_FRAME_MS 120
#define MAX_OUTPUT_RATE 48000

struct xz_audio {
    audio_capture_sub_handle_t input;
    audio_mixer_track_handle_t output;
    void *encoder, *decoder;
    int16_t input_pcm[XZ_INPUT_SAMPLES];
    xz_quiet_t quiet;
    size_t buffered, output_samples;
    uint8_t output_channels;
    uint8_t *encoded;
    int capacity;
    int16_t *pcm;
};

void xz_audio_close(xz_audio_t a)
{
    if (a) {
        if (a->input) {
            audio_capture_close_subscriber(a->input);
        }
        if (a->output) {
            audio_mixer_close_track(a->output);
        }
        if (a->encoder) {
            esp_opus_enc_close(a->encoder);
        }
        if (a->decoder) {
            esp_opus_dec_close(a->decoder);
        }
        free(a->encoded);
        free(a->pcm);
        free(a);
    }
}

esp_err_t xz_audio_open(xz_audio_t *out)
{
    *out = NULL;
    xz_audio_t a = calloc(1, sizeof(*a));
    if (!a) {
        return ESP_ERR_NO_MEM;
    }
    audio_capture_handle_t input;
    audio_mixer_handle_t mixer;
    const audio_capture_sub_format_t format = {.sample_rate = XZ_INPUT_HZ, .channels = 1, .bits = 16};
    uint32_t rate = 0;
    uint8_t bits = 0;
    esp_err_t err = audio_hub_get_capture(&input);
    if (err == ESP_OK) {
        err = audio_hub_get_mixer(&mixer);
    }
    if (err == ESP_OK) {
        err = audio_capture_open_subscriber(input, AUDIO_CAPTURE_SUB_SYSTEM, &format, "xiaozhi", &a->input);
    }
    if (err == ESP_OK) {
        err = audio_mixer_open_track(mixer, AUDIO_MIXER_TRACK_SYSTEM, "xiaozhi", &a->output);
    }
    if (err == ESP_OK) {
        err = audio_mixer_track_info(a->output, &rate, &a->output_channels, &bits);
    }
    if (err == ESP_OK && (bits != 16 || (a->output_channels != 1 && a->output_channels != 2) ||
                          (rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != MAX_OUTPUT_RATE))) {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    esp_opus_enc_config_t enc = ESP_OPUS_ENC_CONFIG_DEFAULT();
    enc.sample_rate = XZ_INPUT_HZ;
    enc.channel = 1;
    enc.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    enc.bitrate = ESP_OPUS_BITRATE_AUTO;
    enc.application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO;
    enc.enable_dtx = true;
    enc.enable_vbr = true;
    if (err == ESP_OK && esp_opus_enc_open(&enc, sizeof(enc), &a->encoder) != ESP_AUDIO_ERR_OK) {
        err = ESP_FAIL;
    }
    int frame = 0;
    if (err == ESP_OK && (esp_opus_enc_get_frame_size(a->encoder, &frame, &a->capacity) != ESP_AUDIO_ERR_OK ||
                          frame != sizeof(a->input_pcm) || a->capacity <= 0)) {
        err = ESP_ERR_INVALID_SIZE;
    }
    // libopus decodes the wire stream directly at the mixer's native sample rate.
    esp_opus_dec_cfg_t dec = ESP_OPUS_DEC_CONFIG_DEFAULT();
    dec.sample_rate = rate;
    dec.channel = 1;
    dec.frame_duration = ESP_OPUS_DEC_FRAME_DURATION_120_MS;
    dec.self_delimited = false;
    if (err == ESP_OK && esp_opus_dec_open(&dec, sizeof(dec), &a->decoder) != ESP_AUDIO_ERR_OK) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        a->output_samples = rate * OPUS_MAX_FRAME_MS / 1000;
        a->pcm = calloc(a->output_samples * a->output_channels, sizeof(int16_t));
        a->encoded = malloc(a->capacity);
        if (!a->pcm || !a->encoded) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err != ESP_OK) {
        xz_audio_close(a);
    } else {
        *out = a;
    }
    return err;
}

esp_err_t xz_audio_clear_input(xz_audio_t a)
{
    a->buffered = 0;
    memset(&a->quiet, 0, sizeof(a->quiet));
    return audio_capture_sub_flush(a->input);
}

esp_err_t xz_audio_capture(xz_audio_t a, xz_transport_t t, bool *sent, bool *quiet)
{
    *sent = *quiet = false;
    uint8_t *pcm = (uint8_t *)a->input_pcm;
    a->buffered += audio_capture_sub_read(a->input, pcm + a->buffered, sizeof(a->input_pcm) - a->buffered, 0);
    if (a->buffered < sizeof(a->input_pcm)) {
        return ESP_OK;
    }
    a->buffered = 0;
    *quiet = xz_quiet_frame(&a->quiet, a->input_pcm);
    esp_audio_enc_in_frame_t input = {.buffer = pcm, .len = sizeof(a->input_pcm)};
    esp_audio_enc_out_frame_t output = {.buffer = a->encoded, .len = a->capacity};
    if (esp_opus_enc_process(a->encoder, &input, &output) != ESP_AUDIO_ERR_OK || output.encoded_bytes > XZ_OPUS_BYTES) {
        return ESP_FAIL;
    }
    if (!output.encoded_bytes) {
        return ESP_OK;
    }
    return xz_transport_audio(t, a->encoded, output.encoded_bytes, sent);
}

static esp_err_t write_output(xz_audio_t a, size_t total)
{
    size_t written = 0;
    while (written < total) {
        size_t n = audio_mixer_track_write(a->output, (uint8_t *)a->pcm + written, total - written);
        if (!n) {
            return ESP_ERR_TIMEOUT;
        }
        written += n;
    }
    return ESP_OK;
}

#if CONFIG_APP_XIAOZHI_WAKE_WORD
esp_err_t xz_audio_ready_tone(xz_audio_t a)
{
    // Reuse decoder scratch at the mixer's rate. The silent tail lets the
    // last tone frame reach the DAC before listen() discards pending input.
    enum { TONE_MS = 80, TONE_HZ = 800, PEAK = 4096 };
    const size_t count = a->output_samples * TONE_MS / OPUS_MAX_FRAME_MS;
    const size_t total = a->output_samples * a->output_channels * sizeof(int16_t);
    const float pi = 3.14159265f;
    memset(a->pcm, 0, total);
    for (size_t i = 0; i < count; ++i) {
        float phase = pi * i / count;
        int16_t sample = (int16_t)(PEAK * sinf(phase) * sinf(phase * (2 * TONE_HZ * TONE_MS / 1000)));
        for (unsigned ch = 0; ch < a->output_channels; ++ch) {
            a->pcm[i * a->output_channels + ch] = sample;
        }
    }
    esp_err_t err = write_output(a, total);
    return err == ESP_OK ? xz_audio_drain(a) : err;
}
#endif

esp_err_t xz_audio_play(xz_audio_t a, uint8_t *data, size_t bytes, bool wait)
{
    if (!wait) {
        audio_mixer_track_status_t status;
        esp_err_t err = audio_mixer_track_get_status(a->output, &status);
        if (err != ESP_OK) {
            return err;
        }
        // This worker is the track's only writer. Let it poll the network
        // while the mixer makes room, without advancing the Opus decoder.
        size_t nominal = a->output_samples * XZ_FRAME_MS / OPUS_MAX_FRAME_MS *
                         a->output_channels * sizeof(int16_t);
        if (status.queued_bytes && status.capacity_bytes - status.queued_bytes < nominal) {
            return ESP_ERR_NOT_FINISHED;
        }
    }
    esp_audio_dec_in_raw_t raw = {.buffer = data, .len = bytes};
    esp_audio_dec_out_frame_t frame = {.buffer = (uint8_t *)a->pcm, .len = a->output_samples * sizeof(int16_t)};
    esp_audio_dec_info_t info = {0};
    if (esp_opus_dec_decode(a->decoder, &raw, &frame, &info) != ESP_AUDIO_ERR_OK || frame.decoded_size > frame.len) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (a->output_channels == 2) {
        for (size_t i = frame.decoded_size / sizeof(int16_t); i > 0; i--) {
            int16_t value = a->pcm[i - 1];
            a->pcm[2 * i - 1] = a->pcm[2 * i - 2] = value;
        }
    }
    return write_output(a, frame.decoded_size * a->output_channels);
}

esp_err_t xz_audio_drain(xz_audio_t a)
{
    return audio_mixer_track_flush(a->output);
}
