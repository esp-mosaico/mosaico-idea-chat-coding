/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "claw_app_service.h"
#include "cJSON.h"

#define APP_DESKTOP_OFFLINE ((esp_err_t)0x7e03)
#define APP_DESKTOP_UNKNOWN ((esp_err_t)0x7e04)
#define APP_DESKTOP_UNDELIVERED ((esp_err_t)0x7e05)
#define APP_DESKTOP_EXITED ((esp_err_t)0x7e06)
#define APP_DESKTOP_NO_RECEIPT ((esp_err_t)0x7e07)

typedef struct {
    const claw_app_desktop_request_t *request;
    const char *command;
    const cJSON *payload;
    bool reused;
} app_desktop_launch_t;

esp_err_t app_desktop_validate(const cJSON *commands, const app_desktop_launch_t *launch, bool *auto_start);
esp_err_t app_desktop_launch(claw_app_service_handle_t service, const char *id, app_desktop_launch_t *launch,
                             claw_lua_job_id_t job);
esp_err_t app_desktop_state(claw_app_service_handle_t service, const char *id, const claw_app_desktop_request_t *request,
                            bool close, claw_lua_job_id_t job, const char **state);
esp_err_t app_desktop_invoke(claw_app_service_handle_t service, const char *id, const char *job,
                             const app_desktop_launch_t *launch, const char *payload, claw_result_handle_t *result);
esp_err_t app_desktop_command_result(claw_app_service_handle_t service, const claw_app_desktop_request_t *request,
                                     const char *app_id, const char *command_id, claw_result_handle_t *result);
esp_err_t app_desktop_execute(claw_app_service_handle_t service, const claw_app_desktop_request_t *request,
                              claw_result_handle_t *result);
