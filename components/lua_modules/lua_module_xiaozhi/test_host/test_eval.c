/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"
#include "xiaozhi_quiet.h"

extern void host_advance_time(int64_t us);

struct xz_transport {
    cJSON *reply;
    bool failed;
};

esp_err_t xz_transport_json(xz_transport_t net, const cJSON *root)
{
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(payload, "result");
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(result, "content");
    net->failed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(result, "isError"));
    cJSON_Delete(net->reply);
    net->reply = cJSON_Parse(xz_string(cJSON_GetArrayItem(content, 0), "text"));
    assert(net->reply);
    return ESP_OK;
}

static esp_err_t call(xz_tools_t tools, xz_transport_t net, const char *name, const char *args)
{
    cJSON *rpc = cJSON_Parse("{\"jsonrpc\":\"2.0\",\"method\":\"tools/call\",\"params\":{}}");
    cJSON *params = cJSON_GetObjectItemCaseSensitive(rpc, "params");
    assert(cJSON_AddNumberToObject(rpc, "id", esp_timer_get_time()));
    assert(cJSON_AddStringToObject(params, "name", name));
    assert(cJSON_AddItemToObject(params, "arguments", cJSON_Parse(args)));
    esp_err_t err = xz_tools_message(tools, net, "eval", rpc);
    cJSON_Delete(rpc);
    return err;
}

static void test_eval_calls(void)
{
    // No router, App service or voice channel. Any dispatch past the mock is an error.
    struct claw_xiaozhi_service service = {0};
    struct xz_transport net = {0};
    xz_tools_t tools;
    assert(xz_tools_open(&service, &tools) == ESP_OK);
    xz_eval_t *eval = &service.eval;
    eval->calls = cJSON_CreateArray();
    assert(call(tools, &net, "apps", "{\"action\":\"list\"}") == ESP_OK);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(net.reply, "apps")) == 3);
    assert(call(tools, &net, "apps", "{\"action\":\"list\",\"cursor\":1}") == ESP_OK);
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(net.reply, "apps")) == 2);
    assert(call(tools, &net, "apps", "{\"action\":\"list\",\"cursor\":-1}") == ESP_OK && net.failed);
    assert(call(tools, &net, "apps", "{\"action\":\"describe\",\"app_id\":\"pixel_studio\"}") == ESP_OK);
    assert(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(net.reply, "commands"), "control"));
    assert(call(tools, &net, "apps", "{\"action\":\"status\",\"app_id\":\"dino\"}") == ESP_OK);
    assert(!strcmp(xz_string(net.reply, "status"), "stopped"));
    assert(call(tools, &net, "apps", "{\"action\":\"describe\",\"app_id\":\"absent\"}") == ESP_OK);
    assert(net.failed && !xz_eval_done(eval));
    assert(call(tools, &net, "apps", "{\"action\":\"start\",\"app_id\":\"dino\"}") == ESP_OK);
    assert(xz_eval_done(eval) && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(net.reply, "mock")));
    assert(cJSON_GetArraySize(eval->calls) == 7);
    xz_eval_clear(eval);
    eval->calls = cJSON_CreateArray();
    assert(call(tools, &net, "agent", "{\"action\":\"ask\",\"text\":\"test\"}") == ESP_OK);
    assert(xz_eval_done(eval) && !service.status.agent_calls && !service.jobs[0]);
    cJSON *snapshot = cJSON_CreateObject();
    assert(xz_eval_snapshot(eval, snapshot) == ESP_OK);
    xz_eval_clear(eval);
    cJSON *first = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(snapshot, "calls"), 0);
    assert(!strcmp(xz_string(cJSON_GetObjectItemCaseSensitive(first, "arguments"), "text"), "test"));
    cJSON_Delete(snapshot);
    // A trace allocation failure must not fall back to the real tool.
    assert(call(tools, &net, "agent", "{\"action\":\"ask\",\"text\":\"test\"}") != ESP_OK);
    assert(!service.status.agent_calls && !service.jobs[0]);
    xz_tools_close(tools);
    cJSON_Delete(net.reply);
}

static void test_pcm(void)
{
    int16_t frame[XZ_INPUT_SAMPLES];
    xz_eval_t eval = {.bytes = sizeof(frame) + sizeof(int16_t)};
    eval.pcm = malloc(eval.bytes);
    assert(eval.pcm);
    memset(eval.pcm, 1, eval.bytes);
    assert(!xz_eval_frame(&eval, frame));
    host_advance_time(XZ_FRAME_MS * 1000);
    assert(xz_eval_frame(&eval, frame) && !memcmp(frame, eval.pcm, sizeof(frame)));
    assert(!eval.end_us && !xz_eval_frame(&eval, frame));
    host_advance_time(XZ_FRAME_MS * 1000);
    assert(xz_eval_frame(&eval, frame) && eval.end_us > eval.start_us);
    assert(frame[0] && !frame[1] && !frame[XZ_INPUT_SAMPLES - 1]);
    int64_t end = eval.end_us;
    host_advance_time(XZ_FRAME_MS * 1000);
    assert(xz_eval_frame(&eval, frame) && !frame[0] && eval.end_us == end);
    assert(!xz_eval_done(&eval));
    host_advance_time(20000000);
    assert(xz_eval_done(&eval));
    xz_eval_clear(&eval);
}

int main(void)
{
    test_eval_calls();
    test_pcm();
    puts("Xiaozhi PCM pacing and MCP isolation passed");
    return 0;
}
