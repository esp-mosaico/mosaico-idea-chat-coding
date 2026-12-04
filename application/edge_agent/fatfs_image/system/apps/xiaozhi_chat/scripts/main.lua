-- SPDX-License-Identifier: Apache-2.0
local lv = require("lvgl")
local ipc = require("thread").ipc
local chat <close> = assert(require("xiaozhi").open_chat())

lv.init()
local screen = lv.create_screen()
local sw, sh = screen:get_size()
local ox, oy, width, height = require("display_shape").new(sw, sh):safe_rect()
local scale = math.min(width / 450, height / 360, 1.3)
local function px(n) return math.max(1, math.floor(n * scale + 0.5)) end
local font = lv.font_load({size = px(23), cache_size = 180})
local small = lv.font_load({size = px(18), cache_size = 96})
local heading = lv.font_load({size = px(26), cache_size = 48})
local S = lv.SYMBOL
local ink, text, muted = "#0D1721", "#F5F9FD", "#B4C7DA"
local surface, mint, green = "#203447", "#81F5CE", "#153D3B"
local red, wine, gold = "#FFADB1", "#49282F", "#FFCE7C"
local margin, gap, pad, tag = px(16), px(10), px(11), px(50)
local left, right = ox + margin, ox + width - margin
local top, bottom = oy + px(12), oy + height - px(14)
local w, hh, fh = right - left, px(48), px(54)
local bh = bottom - top - hh - fh - gap * 3
local by = top + hh + gap * 2

lv.set_default_font(font)
screen:set_style({pad = 0, bg_color = ink, text_color = text})
screen:clear_flag("SCROLLABLE")
local function button(x, y, bw, h, caption, bg, fg)
    return lv.button(screen, {
        x = x, y = y, w = bw, h = h, pad = 0, radius = h // 2, border_width = 0,
        bg_color = bg, text_color = fg, text = caption
    })
end
local function panel(parent, x, y, pw, h, bg, radius)
    local obj = lv.object(parent, {
        x = x, y = y, w = pw, h = h, bg_color = bg,
        radius = radius, pad = 0, border_width = 0
    })
    obj:clear_flag("SCROLLABLE")
    return obj
end
local function visible(obj, show)
    if show then obj:clear_flag("HIDDEN") else obj:add_flag("HIDDEN") end
end

local back = button(left, top, hh, hh, S.LEFT, surface, text)
local title = lv.label(screen, {x = left + hh + gap, y = top + px(5), text = "小智对话", font = heading})
local light = panel(screen, right - px(182), top, px(182), hh, green, hh // 2)
local status = lv.label(light, {text = "", font = small, align = "center"})
panel(screen, left, top + hh + gap, w, px(1), surface, 0)

local body = panel(screen, left, by, w, bh, ink, 0)
body:add_flag("SCROLLABLE")
body:set_scroll({dir = "ver", scrollbar = "active"})
local empty = panel(screen, left, by, w, bh, ink, 0)
local markSize = math.min(px(92), bh // 3)
local markY = math.max(0, (bh - markSize - px(98)) // 2)
local mark = panel(empty, (w - markSize) // 2, markY, markSize, markSize, green, markSize // 2)
for i, fraction in ipairs({0.18, 0.39, 0.58, 0.36, 0.19}) do
    local h = math.floor(markSize * fraction)
    local bar = math.max(2, markSize // 14)
    local x = (markSize - bar) // 2 + (i - 3) * (markSize // 8)
    panel(mark, x, (markSize - h) // 2, bar, h, mint, bar)
end
local promptY = markY + markSize + px(14)
local prompt = lv.label(empty, {x = 0, y = promptY, w = w, h = lv.SIZE_CONTENT,
    text = "", font = heading, text_align = "center"})
local hint = lv.label(empty, {x = gap, y = promptY + px(40), w = w - 2 * gap, h = lv.SIZE_CONTENT,
    text = "", text_color = muted, font = small, text_align = "center"})

local navW = px(146)
local mainW = w - navW - gap
local nav = button(left, bottom - fh, navW, fh, "查看上文", surface, muted)
local action = button(right - mainW, bottom - fh, mainW, fh, "结束对话", wine, red)
local generation, rows, lastId = nil, {}, 0
local state, lastStyle, navMode, request, notice, taskRow
local active = {provisioning = true, pairing = true, connecting = true, listening = true, speaking = true}
local tools = {
    ask_agent = {"正在询问 ESP-Claw Agent", "ESP-Claw Agent"},
    get_agent_result = {"正在查询任务", "查询任务"},
    cancel_agent_task = {"正在请求取消", "取消请求"},
    read_device_status = {"正在读取设备状态", "设备状态"}
}
tools.get_lua_result = tools.get_agent_result
tools.cancel_lua_task = tools.cancel_agent_task
local phases = {running = "后台处理中", background = "已转后台", cancelling = "正在取消",
    done = "已完成", failed = "执行失败", timeout = "执行超时", cancelled = "已取消",
    rejected = "启动失败", undelivered = "发送失败"}

-- Size short messages to their text. LVGL wraps the rest using the loaded CJK font.
local function bubble(row, role, value, user)
    if value == "" then return end
    local b = row[role]
    local mw = math.min(w - tag - gap - px(30), 2 * pad + px(24) * (utf8.len(value) or #value))
    if not b then
        local name = lv.label(body, {
            x = user and w - tag or 0, y = 0, w = tag, h = lv.SIZE_CONTENT,
            text = user and "我" or "小智", text_align = "center", font = small,
            text_color = user and muted or mint
        })
        local message = lv.label(body, {
            w = mw, h = lv.SIZE_CONTENT, pad = pad, radius = px(15), bg_opa = 255,
            bg_color = user and "#245278" or surface, text_color = text, text = value
        })
        b = {name = name, message = message}
        row[role] = b
    elseif b.value ~= value then
        b.message:set_size(mw, lv.SIZE_CONTENT)
        b.message:set_text(value)
    end
    b.x, b.value = user and w - tag - gap - mw or tag + gap, value
end

local function update(t)
    local row = rows[t.id] or {}
    rows[t.id], lastId = row, math.max(lastId, t.id)
    bubble(row, "user", t.user, true)
    bubble(row, "reply", t.reply, false)
    if t.tool then
        local tool = tools[t.tool] or {"正在运行 " .. t.tool, t.tool}
        local running, done = t.phase == "running", t.phase == "done"
        row.pending = running
        if not row.tool then
            row.tool = lv.label(body, {w = w - tag - gap, h = lv.SIZE_CONTENT, font = small, text = ""})
        end
        local busy = running or t.phase == "background"
        row.tool:set_style({text_color = busy and gold or done and mint or red})
        row.tool:set_text(running and (S.CLOCK .. "  " .. tool[1]) or
            ((busy and S.CLOCK or done and S.OK or S.WARNING) .. "  " .. tool[2] .. " · " .. (phases[t.phase] or "失败")))
    end
end

local function place(b, y, user)
    if not b then return y end
    b.name:set_pos(user and w - tag or 0, y + pad)
    b.message:set_pos(b.x, y)
    local _, h = b.message:get_size()
    return y + h + gap
end
local function remove(b)
    if b then b.name:delete() b.message:delete() end
end

-- Keep background results separate from Xiaozhi's spoken replies.
local function update_task(task)
    if taskRow then remove(taskRow.reply) end
    taskRow = nil
    if not task then return end
    local busy = task.phase == "running" or task.phase == "cancelling"
    local caption = "ESP-Claw #" .. task.id .. " · " .. phases[task.phase]
    if task.result ~= "" then caption = caption .. "\n" .. task.result end
    taskRow = {after = lastId}
    bubble(taskRow, "reply", caption, false)
    taskRow.reply.name:set_text("任务")
    taskRow.reply.name:set_style({text_color = busy and gold or task.phase == "done" and mint or red})
end

local function render_turn(s)
    local pos, limit = body:get_scroll_y()
    local following = limit - pos <= gap
    -- Remember the top visible turn before eviction or edits above the viewport.
    local anchor, offset
    for id, row in pairs(rows) do
        if id < s.first then
            remove(row.user)
            remove(row.reply)
            if row.tool then row.tool:delete() end
            rows[id] = nil
        elseif row.y <= pos and (not anchor or id > anchor) then
            anchor, offset = id, pos - row.y
        end
    end
    if s.turn then update(s.turn) end
    if s.task ~= nil then update_task(s.task) end
    body:get_scroll_y() -- Settle wrapped heights before positioning the bubbles.
    local y = 0
    local first = math.max(s.first, 1)
    if taskRow and taskRow.after < first then y = place(taskRow.reply, y, false) + gap end
    for id = first, lastId do
        local row = rows[id]
        if row then
            row.y = y
            y = place(row.user, y, true)
            if row.tool then
                row.tool:set_pos(tag + gap, y)
                local _, h = row.tool:get_size()
                y = y + h + gap
            end
            y = place(row.reply, y, false) + gap
        end
        if taskRow and taskRow.after == id then y = place(taskRow.reply, y, false) + gap end
    end
    body:scroll_to_y(following and y or anchor and rows[anchor].y + offset or 0)
end

local function navigation()
    local pos, limit = body:get_scroll_y()
    local mode = limit <= gap and "none" or limit - pos <= gap and "history" or "latest"
    if mode == navMode then return end
    navMode = mode
    visible(nav, mode ~= "none")
    if mode == "none" then
        action:set_pos(left + (w - mainW) // 2, bottom - fh)
    else
        action:set_pos(right - mainW, bottom - fh)
        nav:set_style({text_color = mode == "latest" and mint or muted})
        nav:set_text(mode == "latest" and "回到最新" or "查看上文")
    end
end

local descriptions = {
    provisioning = {S.SYNC_ALT, "准备连接", "正在连接小智", "连接成功后即可说话"},
    connecting = {S.SYNC_ALT, "正在连接", "正在连接小智", "连接成功后即可说话"},
    pairing = {S.LOCK, "等待绑定", "需要绑定设备", "在网页「服务」查看激活码，再到小智控制台绑定"},
    listening = {S.MICROPHONE, "正在听", "请说话", "说完稍停，小智就会回答"},
    waiting = {S.CLOCK, "等待回答"},
    tool = {S.CLOCK, "调用工具"},
    speaking = {S.VOLUME_MAX, "小智在说话"},
    stopping = {S.CLOCK, "正在结束"},
    ready = {S.CHECK_CIRCLE, "已结束", "对话已结束", "点击下方按钮开始新对话"},
    disabled = {S.LOCK, "服务未开启", "开启小智语音", "在设备网页「服务」中开启小智语音并保存"},
    error = {S.WARNING, "连接失败", "请检查网络", "确认设备联网后重试"},
    timeout = {S.CLOCK, "连接超时", "连接超时", "请稍后重试"},
    udp_timeout = {S.CLOCK, "语音链路超时", "语音链路超时", "请检查网络后重试"},
    memory = {S.WARNING, "内存不足", "内存不足", "请关闭其他任务后重试"}
}

local function present(s)
    local current = s.state
    local shared = active[current] and not s.owned
    local key = current
    if current == "speaking" or current == "listening" then
        if rows[lastId] and rows[lastId].pending then key = "tool"
        elseif s.waiting then key = "waiting" end
    elseif current == "error" then
        if s.transport_error == "UDP probe timeout" then key = "udp_timeout"
        elseif s.error == "ESP_ERR_TIMEOUT" then key = "timeout"
        elseif s.error == "ESP_ERR_NO_MEM" then key = "memory" end
    end
    if state ~= current then notice = nil end
    state = current
    local blank = lastId == 0 and not taskRow
    local style = table.concat({current, key, shared and "+" or "-", blank and "+" or "-",
        s.unavailable and "!" or "", notice or ""})
    if style == lastStyle then return end
    lastStyle = style
    local d = descriptions[key] or descriptions.error
    local bad = current == "error" or current == "disabled" or notice
    local hot = key == "listening" or key == "speaking"
    local fg = bad and red or hot and mint or key == "tool" and gold or muted
    title:set_text(shared and "小智 · 共享" or "小智对话")
    light:set_style({bg_color = bad and wine or hot and green or surface})
    status:set_style({text_color = fg})
    status:set_text(d[1] .. "  " .. (notice or d[2]))
    visible(empty, blank)
    if blank then
        prompt:set_text(d[3] or d[2])
        hint:set_text(s.unavailable and "内存不足，暂时无法显示字幕" or
            shared and key == "listening" and "返回桌面后对话会继续" or d[4] or "")
    end
    local busy = current == "stopping" or current == "disabled"
    local stop = active[current]
    action:set_style({bg_color = busy and surface or stop and wine or mint,
        text_color = busy and muted or stop and red or ink})
    action:set_text(stop and "结束对话" or current == "stopping" and "正在结束" or
        current == "disabled" and "等待开启" or current == "error" and "重试" or "开始新对话")
end

back:on("clicked", function() request = "back" end)
action:on("clicked", function()
    if state ~= "stopping" and state ~= "disabled" then request = active[state] and "end" or "start" end
end)
nav:on("clicked", function()
    local pos, limit = body:get_scroll_y()
    body:scroll_to_y(navMode == "latest" and limit or pos - bh + gap)
end)
screen:load()
request = "start"
while request ~= "back" do
    if request == "start" then
        if not chat:start() then notice = "未能启动" end
    elseif request == "end" then
        if not chat:end_conversation() then notice = "会话已变更" end
    end
    request = nil
    local s = chat:poll()
    if generation ~= s.generation or (s.first == 0 and lastId > 0) then
        body:clean()
        body:scroll_to_y(0)
        taskRow = nil
        rows, generation, lastId, lastStyle, notice = {}, s.generation, 0, nil, nil
    end
    if s.turn or s.task ~= nil then render_turn(s) end
    navigation()
    present(s)
    local ready = assert(ipc.wait({"lvgl", "cancel"}, s.more and 0 or 140))
    if ready.cancel then break end
    if ready.lvgl then lv.process_events(0, 8) end
end
chat:close()
lv.deinit()
