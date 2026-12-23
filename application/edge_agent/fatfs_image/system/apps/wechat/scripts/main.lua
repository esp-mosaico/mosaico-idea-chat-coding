-- The IM host owns the channel and login worker. This foreground App only renders their snapshots.
local app, lvgl, system = require("app"), require("lvgl"), require("system")
local wifi, wechat = require("wifi"), require("im").wechat
local floor, min, max = math.floor, math.min, math.max
local english = system.ui_language() == "en"
local function tr(zh, en) return english and en or zh end

local colors = {
    bg = "#0b1014", surface = "#222c33", text = "#f3f8f7", muted = "#a9b8bf",
    green = "#42e698", warning = "#ffbc74",
}
local messages = {
    disabled = tr("微信未启用", "WeChat disabled"),
    unbound = tr("微信未绑定", "Not linked"),
    connecting = tr("微信连接中…", "Connecting…"),
    connected = tr("微信已连接", "Connected"),
    retrying = tr("微信重连中…", "Reconnecting…"),
    auth_failed = tr("授权失效，请重新绑定", "Sign in again"),
    starting = tr("正在获取二维码…", "Getting code…"),
    waiting_scan = tr("请用微信扫码", "Scan in WeChat"),
    scanned = tr("请在手机上确认", "Approve on your phone"),
    confirmed = tr("确认绑定此账号？", "Link this account?"),
    saving = tr("正在保存…", "Saving…"),
    busy = tr("微信配置中，请稍后重试", "Setup in progress"),
    expired = tr("二维码已过期", "Code expired"),
    error = tr("扫码失败，请重试", "Scan failed"),
    save_failed = tr("保存失败，请重新扫码", "Save failed. Scan again"),
    forbidden = tr("请从应用列表打开微信", "Open from Launcher"),
}
local poll_ms = 500
local screen, x, y, width, height, gap, line, button_h, font, title_font
local action, previous

local function init_view()
    screen = lvgl.create_screen()
    local screen_w, screen_h = screen:get_size()
    x, y, width, height = 0, 0, screen_w, screen_h
    local ok, shape = pcall(require, "display_shape")
    if ok then x, y, width, height = shape.new(width, height):safe_rect() end
    local side = min(width, height)
    gap = max(4, floor(side / 36))
    local content_width = min(width - 2 * gap, 480)
    x, width = x + floor((width - content_width) / 2), content_width
    y, height = y + gap, height - 2 * gap
    local size = max(12, min(22, floor(side / 14)))
    line, button_h = floor(size * 1.6), max(26, min(56, floor(height / 6)))
    font = lvgl.font_load({ size = size, cache_size = 96 })
    title_font = lvgl.font_load({ size = floor(size * 1.3), cache_size = 48 })
    lvgl.set_default_font(font)
    screen:set_style({ bg_color = colors.bg, pad = 0 })
    screen:set_flag("scrollable", false)
    screen:load()
end

local function label(text, top, color, large)
    lvgl.label(screen, {
        x = x, y = top, w = width, text = text, long_mode = "scroll_circular",
        style = { text_color = color, text_align = "center", font = large and title_font or font },
    })
end

local function button(text, key, left, top, w, primary)
    local btn = lvgl.button(screen, {
        unstyled = true, x = left, y = top, w = w, h = button_h, text = text,
        style = {
            main = { bg_color = primary and colors.green or colors.surface, bg_opa = 255,
                     text_color = primary and colors.bg or colors.text, radius = floor(button_h / 3), pad = 0 },
            pressed = { opa = 180 },
        },
    })
    btn:on("clicked", function() action = action or key end)
end

local function draw(page, state, detail, code, online)
    local key = table.concat({ page, state, detail, code or "", tostring(online) }, "\n")
    if key == previous then return end
    previous = key
    screen:clean()
    local bottom = y + height - button_h
    local back = tr("返回", "Back")
    local message = messages[state] or messages.error
    if page == "home" then
        local primary = bottom - gap - button_h
        local middle = y + floor(((online and primary or bottom) - y) / 2)
        label(tr("微信", "WeChat"), middle - line * 2, colors.text, true)
        local color = online and state == "connected" and colors.green or colors.warning
        label(message, middle - floor(line / 2), color)
        label(online and "Wi-Fi  ·  " .. detail or tr("Wi-Fi 未连接", "Wi-Fi offline"), middle + line, colors.muted)
        if online then
            local link = state == "unbound" and tr("绑定微信", "Link WeChat") or tr("重新绑定微信", "Relink WeChat")
            button(link, "start", x, primary, width, true)
        end
        local left = floor(width * 0.35)
        button(back, "exit", x, bottom, left)
        button(tr("重新配网", "Set up Wi-Fi"), "wifi", x + left + gap, bottom, width - left - gap, not online)
        return
    end

    if page == "wifi" then
        message = online and tr("扫码进入基本设置", "Scan for settings") or tr("连接热点后扫码", "Join hotspot and scan")
        if not code then message = tr("等待网络就绪…", "Waiting for network…") end
    end
    if code then
        label(message, y, colors.text)
        local top = y + line
        if detail ~= "" then
            label(detail, top, colors.muted)
            top = top + line
        end
        local size = min(width, bottom - top - gap)
        local ok = pcall(lvgl.qrcode, screen, { data = code, size = size, x = x + floor((width - size) / 2), y = top })
        if not ok then label(tr("二维码显示失败", "Code unavailable"), top + gap, colors.warning) end
    else
        local middle = y + floor((bottom - y) / 2)
        label(message, middle - line, colors.text)
        if detail ~= "" then label(detail, middle + gap, colors.green) end
    end
    if state == "saving" then return end
    if page == "wifi" or state == "forbidden" then
        button(back, "back", x, bottom, width)
    else
        local left = floor(width * 0.35)
        button(back, "back", x, bottom, left)
        local confirm = state == "confirmed"
        local text = confirm and tr("确认绑定", "Confirm link") or tr("刷新二维码", "Refresh code")
        button(text, confirm and "confirm" or "start", x + left + gap, bottom, width - left - gap, true)
    end
end

local function run()
    init_view()
    local page, state, detail, code = "home", nil, "", nil
    local ready = false
    while true do
        local request = action
        action = nil
        if request == "exit" then return end
        if request == "wifi" then
            if system.open_wifi_setup() then return end
            page, state = "wifi", "setup"
        elseif request == "back" then
            if page == "login" then wechat.login_cancel() end
            page = "home"
        elseif request == "start" then
            local ok, err = wechat.login_start()
            page, detail, code = "login", "", nil
            if ok then
                state = "starting"
            else
                wechat.login_cancel()
                state = err.code == "invalid_state" and "busy" or err.code == "forbidden" and "forbidden" or "error"
            end
        elseif request == "confirm" then
            state = wechat.login_confirm() and "saving" or "save_failed"
            detail, code = "", nil
        end

        local net = wifi.status() or {}
        local sta, ap = net.sta or {}, net.ap or {}
        if page == "login" and (state == "starting" or state == "waiting_scan" or state == "scanned" or state == "saving") then
            local snapshot = wechat.login_status()
            if not snapshot then
                wechat.login_cancel()
                state, detail, code = state == "saving" and "save_failed" or "error", "", nil
            elseif snapshot.status == "saved" then
                page = "home"
            else
                state = snapshot.status == "redirected" and "scanned" or snapshot.status
                detail = snapshot.account_id or ""
                code = state == "waiting_scan" and snapshot.qr_data_url or nil
            end
        end
        if page == "home" then
            state, detail, code = wechat.status().state, sta.ssid or "", nil
        elseif page == "wifi" then
            local link = sta.connected and sta or ap
            detail = link.ssid or ""
            code = link.ip and ("http://" .. link.ip .. "/") or nil
        end
        draw(page, state, detail, code, sta.connected)
        if not ready then
            app.ready()
            ready = true
        end
        lvgl.process_events(poll_ms, 8)
    end
end

lvgl.init()
local ok, err = pcall(run)
lvgl.deinit()
if not ok then error(err, 0) end
