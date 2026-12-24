/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "claw_im_host.h"
#include "claw_im_session.h"
#include "claw_lua_module.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Optional device login integration. All handles are borrowed for the runtime lifetime. */
typedef struct {
    claw_im_host_handle_t host; /*!< IM host owning the channel and QR worker */
    void *apps; /*!< Job authority context */
    void *settings; /*!< Settings coordinator context */
    bool (*authorize)(void *apps, const char *job); /*!< Verify the calling root job */
    esp_err_t (*revision)(void *settings, uint32_t *revision); /*!< Snapshot before starting login */
    esp_err_t (*submit)(void *settings, const claw_im_wechat_qr_status_t *login, uint32_t revision,
                        uint32_t *operation); /*!< Submit a confirmed login */
    esp_err_t (*poll)(void *settings, uint32_t operation, bool *done, esp_err_t *result); /*!< Check apply result */
} lua_module_im_wechat_t;

/**
 * @brief Register the "im" Lua module on a Lua runtime
 *
 * @note Borrowed gateway and sessions handles must outlive the runtime and all of its VMs.
 *
 * @param[in] runtime   Lua runtime handle
 * @param[in] gateway   Borrowed IM gateway handle
 * @param[in] sessions  Borrowed IM session manager handle
 * @param[in] wechat    Optional WeChat integration copied at registration
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  runtime, gateway, or sessions is NULL
 *       - ESP_ERR_NO_MEM       Out of memory
 *       - Others               Error from claw_lua_runtime_register_module()
 */
esp_err_t lua_module_im_register(claw_lua_runtime_handle_t runtime, claw_im_gateway_handle_t gateway,
                                 claw_im_session_handle_t sessions, const lua_module_im_wechat_t *wechat);

#ifdef __cplusplus
}
#endif
