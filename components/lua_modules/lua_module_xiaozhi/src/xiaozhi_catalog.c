/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xiaozhi_internal.h"
#include <string.h>

bool xz_tool_available(claw_xiaozhi_handle_t s, const char *name, size_t length)
{
    return (length == strlen(XZ_AGENT_TOOL) && !strncmp(name, XZ_AGENT_TOOL, length)) ||
           (s->apps && length == strlen(XZ_APPS_TOOL) && !strncmp(name, XZ_APPS_TOOL, length));
}

static bool add_name(cJSON *list, const char *name)
{
    cJSON *value = cJSON_CreateString(name);
    if (!cJSON_AddItemToArray(list, value)) {
        cJSON_Delete(value);
        return false;
    }
    return true;
}

static cJSON *tool_schema(cJSON *list, const char *name, const char *description)
{
    cJSON *tool = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(list, tool)) {
        cJSON_Delete(tool);
        return NULL;
    }
    cJSON *schema = cJSON_AddObjectToObject(tool, "inputSchema");
    if (!schema || !cJSON_AddStringToObject(tool, "name", name) || !cJSON_AddStringToObject(tool, "description", description) ||
            !cJSON_AddStringToObject(schema, "type", "object") || !cJSON_AddObjectToObject(schema, "properties")) {
        return NULL;
    }
    return schema;
}

static cJSON *property(cJSON *schema, const char *name, const char *type, const char *description, bool required)
{
    cJSON *prop = cJSON_AddObjectToObject(cJSON_GetObjectItemCaseSensitive(schema, "properties"), name);
    if (!prop || !cJSON_AddStringToObject(prop, "type", type) ||
            (description && !cJSON_AddStringToObject(prop, "description", description))) {
        return NULL;
    }
    if (required) {
        cJSON *names = cJSON_GetObjectItemCaseSensitive(schema, "required");
        if (!names) {
            names = cJSON_AddArrayToObject(schema, "required");
        }
        if (!add_name(names, name)) {
            return NULL;
        }
    }
    return prop;
}

static bool describe_agent(cJSON *list)
{
    cJSON *schema = tool_schema(list, XZ_AGENT_TOOL,
                                "用户要新建应用或游戏、修改功能、写脚本、设置定时或周期任务、循环执行一组动作、按事件触发或跨应用联动时，直接用 ask 把完整目标一次交给本机 Claw。"
                                "即使提到已有应用，也不要先打开它或执行其中一步。要求创建但暂不运行时，只委派创建并保留禁止立即执行的要求。"
                                "复杂任务、设备查询和脚本执行也用 ask。仅讨论、举例、复述或明确禁止调用工具时不调用。"
                                "默认沿用当前会话，首次自动创建。若 Claw 追问，用原会话编号和 ask 转达回答。"
                                "pending 等待接纳，running 已接纳。两者都勿重发。用户追问进度或收到 " XZ_AGENT_HINT " N 时用 get_result 查询并按实际结果播报。"
                                "仅在用户要求时取消任务、切换或新建会话。会话重名时先询问。");
    if (!schema) {
        return false;
    }
    cJSON *action = property(schema, "action", "string", "每次只传所选操作的参数", true);
    cJSON *actions = action ? cJSON_AddArrayToObject(action, "enum") : NULL;
    return actions && add_name(actions, XZ_AGENT_ASK) && add_name(actions, XZ_AGENT_GET_RESULT) &&
           add_name(actions, XZ_AGENT_CANCEL_TASK) && add_name(actions, XZ_AGENT_LIST_SESSIONS) &&
           add_name(actions, XZ_AGENT_CREATE_SESSION) && add_name(actions, XZ_AGENT_SELECT_SESSION) &&
           property(schema, "text", "string", "仅 ask 必填。完整转达任务或追问，保留原话中的对象、数值、时间、触发条件和否定要求。", false) &&
           property(schema, "task_id", "integer", "cancel_task 必填。get_result 省略时查最近一次，收到提醒时填提醒中的编号", false) &&
           property(schema, "claw_session_id", "integer", "select_session 必填。ask 可选，仅指定本轮目标", false) &&
           property(schema, "query", "string", "仅 list_sessions，按会话名称片段查找", false) &&
           property(schema, "cursor", "integer", "仅 list_sessions，上一页的 next_cursor", false) &&
           property(schema, "title", "string", "仅 create_session，新建并选中会话，省略时由首条消息命名", false) &&
           cJSON_AddFalseToObject(schema, "additionalProperties");
}

static bool describe_apps(cJSON *list)
{
    cJSON *schema = tool_schema(list, XZ_APPS_TOOL,
                                "仅用于查询或立即使用本机允许语音访问的已有应用。现有命令能完整满足用户要求时才执行。"
                                "新建应用、修改功能、写脚本、设置定时任务、循环执行多步操作或事件联动直接交给 " XZ_AGENT_TOOL " 的 ask，不要先查目录或执行其中一步。"
                                "仅讨论、举例、复述或明确禁止调用工具时不调用。"
                                "先 list 按名称找 app_id 和 run_mode，重名先询问。start 启动，started 仅表示已受理，"
                                "status 查状态。describe 查看允许的命令和参数，再 invoke 调用并按真实回复播报。"
                                "busy 不抢占前台。stop 仅在用户要求停止本次对话启动的应用时使用。超时勿重复执行。有 command_id 时用 command_result 查迟到回复。");
    if (!schema) {
        return false;
    }
    cJSON *action = property(schema, "action", "string", NULL, true);
    cJSON *actions = action ? cJSON_AddArrayToObject(action, "enum") : NULL;
    return actions && add_name(actions, "list") && add_name(actions, "start") &&
           add_name(actions, "describe") && add_name(actions, "status") && add_name(actions, "invoke") && add_name(actions, "command_result") && add_name(actions, "stop") &&
           property(schema, "app_id", "string", "除 list 外必填，使用 list 返回的 ID", false) &&
           property(schema, "wait_ready", "boolean", "仅 start，可等待应用报告 ready", false) &&
           property(schema, "command_id", "string", "仅 command_result，使用原调用的命令编号", false) &&
           property(schema, "command", "string", "仅 invoke，使用 describe 返回的命令名", false) &&
           property(schema, "payload", "object", "仅 invoke。按命令声明填写必需参数，只修改用户指定的设置，省略其余可选字段，不补默认值。", false) &&
           property(schema, "cursor", "integer", "仅 list，可传上一页的 next_cursor", false) &&
           cJSON_AddFalseToObject(schema, "additionalProperties");
}

esp_err_t xz_add_tool_list(claw_xiaozhi_handle_t s, const cJSON *cursor, cJSON *result)
{
    // The entire fixed catalogue fits in one response.
    if (cursor && (!cJSON_IsString(cursor) || cursor->valuestring[0])) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *list = cJSON_AddArrayToObject(result, "tools");
    if (!list) {
        return ESP_ERR_NO_MEM;
    }
    return describe_agent(list) && (!s->apps || describe_apps(list)) ? ESP_OK : ESP_ERR_NO_MEM;
}
