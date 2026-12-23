/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>

#include <stdbool.h>

#include "esp_err.h"
#include "system_ui_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the system UI, display session and event task
 *
 *        Idempotent when already started. Rolls back partial initialization on error.
 *
 * @param[in] config  Optional UI configuration, or NULL for defaults
 *
 * @return
 *       - ESP_OK                 On success, or already started
 *       - ESP_ERR_INVALID_ARG    Invalid language or incomplete voice provider
 *       - ESP_ERR_NO_MEM         Out of memory or task/queue creation failed
 *       - ESP_ERR_INVALID_STATE  Display handle is NULL or resolution is invalid
 *       - ESP_ERR_TIMEOUT        Timed out acquiring internal lock
 *       - Others                 Error from display_service, vibration init, or UI creation
 */
esp_err_t system_ui_start(const system_ui_config_t *config);

/**
 * @brief Update built-in labels without interrupting the active App or voice session
 *
 * @param[in] language  Display language to use
 *
 * @return
 *       - ESP_OK                 Updated or already selected
 *       - ESP_ERR_INVALID_ARG    Unsupported language
 *       - ESP_ERR_INVALID_STATE  UI is not running
 *       - Others                 Display lock error
 */
esp_err_t system_ui_set_language(system_ui_language_t language);

/**
 * @brief Stop the system UI and tear down its event task, LVGL views and display session
 */
void system_ui_stop(void);

/**
 * @brief Cooperatively shut down the system UI within a timeout
 *
 *        Signals the UI event task to stop and waits up to timeout_ms before tearing down
 *        the UI. On timeout, retains the task and view for a later retry.
 *
 * @param[in] timeout_ms  Maximum wait time for the event task to exit, in milliseconds
 *
 * @return
 *       - ESP_OK           On success
 *       - ESP_ERR_TIMEOUT  Event task or AI key did not quiesce in time
 *       - Others           Display lock or AI key teardown error
 */
esp_err_t system_ui_quiesce(uint32_t timeout_ms);

/**
 * @brief Check whether the system UI is currently started
 *
 * @return
 *       - true   Display service and system UI are both running
 *       - false  Stopped or display service lock unavailable
 */
bool system_ui_is_started(void);

/**
 * @brief Get the system UI language.
 * @return Static language tag (zh-CN or en), or NULL on lock failure.
 */
const char *system_ui_get_language(void);

/**
 * @brief Select Wi-Fi setup on the home screen for display after an App exits.
 * @return ESP_OK if selected, ESP_ERR_NOT_SUPPORTED if unavailable, or a display lock error.
 */
esp_err_t system_ui_prepare_wifi_setup(void);

/**
 * @brief Switch the display to the system UI home screen
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  System UI is not started, or an exclusive display session is active
 *       - Others                 Error from display_service_lock()
 */
esp_err_t system_ui_show_home(void);

/**
 * @brief Rebuild the home screen immediately, or defer until any exclusive display session exits
 *
 * @return
 *       - ESP_OK                 Home screen reloaded, or reload deferred
 *       - ESP_ERR_INVALID_STATE  System UI is not started
 *       - Others                 Error from display_service_lock() or home screen creation
 */
esp_err_t system_ui_reload_home(void);

/**
 * @brief Register launcher integration callbacks
 *
 * @param[in] callbacks  Callback table
 * @param[in] user_ctx   Opaque context passed to all callbacks
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    callbacks is NULL
 *       - ESP_ERR_INVALID_STATE  System UI is not started
 *       - ESP_ERR_NO_MEM         Failed to create callback mutex
 *       - ESP_ERR_TIMEOUT        Timed out acquiring callback mutex
 */
esp_err_t system_ui_set_callbacks(const system_ui_callbacks_t *callbacks, void *user_ctx);

/**
 * @brief Queue a network state update for the system UI home screen
 *
 *        Copies all borrowed strings before queuing to the UI event task.
 *
 * @param[in] state  Current network state snapshot
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    state is NULL
 *       - ESP_ERR_INVALID_STATE  System UI is not started or event queue is unavailable
 *       - ESP_ERR_TIMEOUT        Event queue remained full past the internal wait limit
 */
esp_err_t system_ui_update_network(const system_ui_network_state_t *state);

/**
 * @brief Queue an overlay for an already admitted voice session, without starting or ending one.
 * @param generation Nonzero, monotonically increasing voice session number.
 * @return ESP_OK if queued, ESP_ERR_INVALID_ARG for zero, ESP_ERR_INVALID_STATE if unavailable,
 *         or ESP_ERR_TIMEOUT if the queue is full. The caller must exclude UI teardown.
 */
esp_err_t system_ui_present_voice(uint32_t generation);

/**
 * @brief Dismiss the matching voice overlay so its newly opened App receives touch
 * @note The caller excludes UI teardown. The voice conversation can finish delivering the launch receipt.
 * @param[in] generation  Nonzero conversation number that admitted the App
 * @return
 *       - ESP_OK               Overlay dismissed or no matching overlay is open
 *       - ESP_ERR_INVALID_ARG  Generation is zero
 *       - Others               Error from display_service_lock()
 */
esp_err_t system_ui_dismiss_voice(uint32_t generation);

/**
 * @brief Trigger a short haptic click feedback pulse if supported by the board
 */
void system_ui_click_feedback(void);

#ifdef __cplusplus
}
#endif
