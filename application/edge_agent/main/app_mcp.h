// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include "cJSON.h"
#include "claw_lua_runtime.h"

/** Capture a session-authorized job on the Mosaico display. */
esp_err_t app_mcp_screenshot(claw_lua_runtime_handle_t runtime, const char *job_id, char **jpeg_base64);

/** Append the host board and development source metadata to a device description. */
bool app_mcp_describe(cJSON *value);
