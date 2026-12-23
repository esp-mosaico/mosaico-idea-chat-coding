/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Current runtime phase of the agent displayed by the home UI
 */
typedef enum {
    SYSTEM_UI_AGENT_NOT_READY, /*!< Agent service is not ready */
    SYSTEM_UI_AGENT_IDLE,      /*!< Agent is idle */
    SYSTEM_UI_AGENT_WORKING,   /*!< Agent is actively executing a turn */
    SYSTEM_UI_AGENT_WAITING,   /*!< Agent is waiting for an external response */
} system_ui_agent_phase_t;

/**
 * @brief Outcome of the most recent completed agent turn
 */
typedef enum {
    SYSTEM_UI_AGENT_RESULT_NONE,        /*!< No completed turn yet */
    SYSTEM_UI_AGENT_RESULT_SUCCEEDED,   /*!< Last turn succeeded */
    SYSTEM_UI_AGENT_RESULT_FAILED,      /*!< Last turn failed */
    SYSTEM_UI_AGENT_RESULT_CANCELLED,   /*!< Last turn was cancelled */
    SYSTEM_UI_AGENT_RESULT_INTERRUPTED, /*!< Last turn was interrupted */
} system_ui_agent_result_t;

/**
 * @brief Snapshot of agent activity polled by the system UI
 */
typedef struct {
    system_ui_agent_phase_t phase;        /*!< Current agent execution phase */
    system_ui_agent_result_t last_result; /*!< Outcome of the last completed turn */
    uint32_t completion_seq;              /*!< Monotonic sequence number incremented on turn completion */
    int64_t completed_at_us;              /*!< Completion timestamp in esp_timer_get_time() microseconds */
    size_t active_subagents;              /*!< Number of active background subagents */
} system_ui_agent_activity_t;

/**
 * @brief Callback polled by the home screen to sample current agent activity
 *
 * @note Invoked under the LVGL lock. Must read a snapshot without waiting or calling LVGL.
 *       The owner must keep user_ctx alive until the system UI is quiesced.
 *
 * @param[out] out       Populated agent activity snapshot
 * @param[in]  user_ctx  Opaque context registered in system_ui_config_t
 *
 * @return ESP_OK when out was populated, or an error code otherwise
 */
typedef esp_err_t (*system_ui_agent_activity_cb_t)(system_ui_agent_activity_t *out, void *user_ctx);

/**
 * @brief Phase of a voice conversation displayed in the system panel
 */
typedef enum {
    SYSTEM_UI_VOICE_CONNECTING, /*!< Opening the connection */
    SYSTEM_UI_VOICE_PAIRING,    /*!< Waiting for device activation */
    SYSTEM_UI_VOICE_LISTENING,  /*!< Ready for speech */
    SYSTEM_UI_VOICE_WAITING,    /*!< Waiting for a reply */
    SYSTEM_UI_VOICE_TOOL,       /*!< Running a device tool */
    SYSTEM_UI_VOICE_SPEAKING,   /*!< Playing the reply */
    SYSTEM_UI_VOICE_STOPPING,   /*!< Releasing the audio channel */
    SYSTEM_UI_VOICE_ENDED,      /*!< Conversation finished */
    SYSTEM_UI_VOICE_BOUND,      /*!< Bound successfully, waiting for an explicit start */
    SYSTEM_UI_VOICE_BINDING_FAILED, /*!< Binding can be retried */
    SYSTEM_UI_VOICE_FAILED,     /*!< Conversation failed */
} system_ui_voice_phase_t;

#define SYSTEM_UI_VOICE_TURNS 20

/** @brief Progress of a device tool or detached Agent task */
typedef enum {
    SYSTEM_UI_WORK_NONE,
    SYSTEM_UI_WORK_RUNNING,
    SYSTEM_UI_WORK_BACKGROUND,
    SYSTEM_UI_WORK_CANCELLING,
    SYSTEM_UI_WORK_DONE,
    SYSTEM_UI_WORK_CANCELLED,
    SYSTEM_UI_WORK_TIMEOUT,
    SYSTEM_UI_WORK_UNKNOWN,
    SYSTEM_UI_WORK_FAILED,
} system_ui_voice_work_t;

/** @brief Panel-owned cursor, status and one changed voice turn */
typedef struct {
    system_ui_voice_phase_t phase; /*!< Current phase */
    esp_err_t error;               /*!< Failure reason, or ESP_OK */
    bool subtitles_unavailable;    /*!< Audio can proceed without subtitles */
    uint32_t revision;             /*!< Input cursor, initially zero. Updated on success */
    uint32_t first;                /*!< Oldest retained turn, or zero */
    uint32_t turn;                 /*!< Changed turn, or zero if up to date */
    bool more;                     /*!< Another change is ready */
    char activation_code[32];      /*!< Current device binding code, if issued */
    char activation_url[384];      /*!< Console address for manual entry and QR encoding */
    char activation_hint[256];     /*!< Console URL or service-provided pairing instructions */
    char tool[64];                 /*!< Tool name without arguments */
    system_ui_voice_work_t tool_phase;
    uint32_t background_task;      /*!< Latest background voice task, or zero */
    system_ui_voice_work_t task_phase;
    bool task_undelivered;         /*!< Execution ended but the output could not be delivered */
    char user[768];                /*!< Recognized speech, UTF-8 */
    char reply[2048];              /*!< Spoken reply, UTF-8 */
    char result[4096];             /*!< Final task output, separate from speech */
} system_ui_voice_snapshot_t;

/**
 * @brief Optional service controls for the system voice panel
 *
 * @note All callbacks run under the display lock. Never wait or call LVGL.
 *       Return ESP_ERR_NOT_FINISHED to retry. Read and end must reject a replaced
 *       generation with ESP_ERR_INVALID_STATE. Keep user_ctx alive until UI quiescence.
 */
typedef struct {
    esp_err_t (*open)(void *ctx, uint32_t *generation, bool *owned); /*!< Start or join, returning a nonzero generation and whether it was started here */
    esp_err_t (*read)(void *ctx, uint32_t generation, system_ui_voice_snapshot_t *inout); /*!< Advance by at most one turn revision */
    esp_err_t (*end)(void *ctx, uint32_t generation); /*!< Request shutdown of only the displayed conversation */
    void *user_ctx;                                    /*!< Borrowed provider context */
    esp_err_t (*peek)(void *ctx, system_ui_voice_phase_t *phase); /*!< Optional Home status without opening a session. Report ENDED when idle. */
} system_ui_voice_config_t;

/** @brief Language of built-in labels, independent of speech and App content */
typedef enum {
    SYSTEM_UI_LANGUAGE_ZH_CN, /*!< Simplified Chinese, with English fallback if the UI font is unavailable */
    SYSTEM_UI_LANGUAGE_EN,    /*!< English */
} system_ui_language_t;

/** @brief Commands serialized by the UI event task outside the display lock. */
typedef enum {
    SYSTEM_UI_WECHAT_READ,    /*!< Refresh the connection or pending login */
    SYSTEM_UI_WECHAT_START,   /*!< Generate or refresh a login code */
    SYSTEM_UI_WECHAT_SAVE,    /*!< Commit the confirmed device login */
    SYSTEM_UI_WECHAT_CANCEL,  /*!< Release the device login only */
} system_ui_wechat_action_t;

/** @brief Connection and binding phases displayed on the device. */
typedef enum {
    SYSTEM_UI_WX_LOADING,      /*!< Waiting for runtime startup */
    SYSTEM_UI_WX_DISABLED,     /*!< Channel switched off */
    SYSTEM_UI_WX_UNBOUND,      /*!< Credentials missing */
    SYSTEM_UI_WX_CONNECTING,   /*!< Waiting for first poll */
    SYSTEM_UI_WX_CONNECTED,    /*!< Poll succeeded */
    SYSTEM_UI_WX_RETRYING,     /*!< Waiting for recovery */
    SYSTEM_UI_WX_AUTH_FAILED,  /*!< Session rejected */
    SYSTEM_UI_WX_STARTING,     /*!< Fetching QR */
    SYSTEM_UI_WX_SCAN,         /*!< Waiting for scan */
    SYSTEM_UI_WX_SCANNED,      /*!< Waiting for phone confirmation */
    SYSTEM_UI_WX_CONFIRM,      /*!< Ready for local confirmation */
    SYSTEM_UI_WX_SAVING,       /*!< Awaiting configuration result */
    SYSTEM_UI_WX_BUSY,         /*!< Web login in progress */
    SYSTEM_UI_WX_FAILED,       /*!< Login failed or code expired */
    SYSTEM_UI_WX_SAVE_FAILED,  /*!< Configuration could not be applied */
} system_ui_wechat_phase_t;

/** @brief Device page state. Never contains a bot token. */
typedef struct {
    system_ui_wechat_phase_t phase; /*!< Current phase */
    uint32_t revision;             /*!< Expected configuration revision at login */
    uint32_t operation;            /*!< Pending configuration operation, zero if none */
    bool login;                    /*!< Device owns the login */
    char qr[256];                  /*!< QR payload for the scanning phase */
    char account[64];              /*!< Bot ID for confirmation */
} system_ui_wechat_view_t;

/**
 * @brief Update the device WeChat view on the UI event task.
 * @param[in] ctx  Borrowed until UI quiescence
 * @param[in] action  Requested operation
 * @param[in,out] view  Page snapshot, NULL for cancellation
 */
typedef void (*system_ui_wechat_cb_t)(void *ctx, system_ui_wechat_action_t action, system_ui_wechat_view_t *view);

/**
 * @brief Startup configuration for system_ui_start()
 */
typedef struct {
    uint32_t buffer_lines;                          /*!< LVGL draw buffer height in lines (0 uses default) */
    uint32_t tick_ms;                               /*!< LVGL tick period in milliseconds (0 uses default) */
    uint32_t task_period_ms;                        /*!< Maximum LVGL task period in milliseconds (0 uses default) */
    const char *font_path;                          /*!< Path to UI font asset, or NULL for default */
    uint32_t font_size;                             /*!< UI font size in pixels (0 uses default) */
    system_ui_agent_activity_cb_t get_agent_activity; /*!< Optional agent activity polling callback */
    void *agent_activity_ctx;                       /*!< User context passed to get_agent_activity */
    system_ui_wechat_cb_t wechat;                  /*!< Optional built-in WeChat page provider */
    void *wechat_ctx;                              /*!< Borrowed provider context */
    system_ui_voice_config_t voice;                 /*!< Optional system voice panel and AI key */
    system_ui_language_t language;                  /*!< Initial display language (defaults to Simplified Chinese) */
    bool show_wifi_setup;                           /*!< Open the network page at startup on homes that support it */
} system_ui_config_t;

/**
 * @brief Network state displayed by the system UI
 */
typedef struct {
    bool sta_connected;      /*!< True when Wi-Fi station has an IP address */
    const char *ap_ssid;     /*!< SoftAP SSID, or NULL if unavailable */
    const char *sta_ssid;    /*!< Station SSID, or NULL if unavailable */
    const char *sta_ip;      /*!< Station IPv4 address string, or NULL if unavailable */
    const char *ap_ip;       /*!< SoftAP IPv4 address string, or NULL if unavailable */
    const char *ap_password; /*!< SoftAP password; NULL if AP credentials are unavailable, empty string for an open AP */
} system_ui_network_state_t;

/**
 * @brief Launcher entry selected by the user
 */
typedef struct {
    const char *id;        /*!< Application or item identifier */
    const char *title;     /*!< Display title */
} system_ui_launcher_item_t;

/**
 * @brief Callback invoked on the UI event task when a launcher item is selected
 *
 * @param[in] item      Selected launcher item descriptor (borrowed for the callback duration)
 * @param[in] user_ctx  Opaque context registered with system_ui_set_callbacks()
 */
typedef void (*system_ui_launcher_select_cb_t)(const system_ui_launcher_item_t *item, void *user_ctx);

/**
 * @brief Integration callbacks registered via system_ui_set_callbacks()
 */
typedef struct {
    system_ui_launcher_select_cb_t on_launcher_select; /*!< Invoked when a launcher item is tapped */
} system_ui_callbacks_t;

#ifdef __cplusplus
}
#endif
