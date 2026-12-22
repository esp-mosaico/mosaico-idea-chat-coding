local Lab=require("mosaico_lab")
local C=Lab.colors
local time=require("time")
local function setup(ui)
    Lab.art.card(ui)
    local reader,uid,confirm,at=true
    local title=ui:label(18,192,444,"请放置卡片",C.cream,true)
    local first=ui:label(22,233,436,"",C.blue)
    local second=ui:label(22,264,436,"",C.blue)
    local write
    local function clear()
        confirm,at=nil,nil
        write:set_text("写第 4 页")
        write:set_style({bg_color=C.amber,text_color=C.ink})
    end
    local function display(s)
        if s and s.data then
            first:set_text("4 - 5    "..s.data:sub(1,16))
            second:set_text("6 - 7    "..s.data:sub(17))
        else first:set_text(""); second:set_text("") end
    end
    local read=ui:button(22,335,210,70,"读取 4 至 7 页",function()
        clear()
        if not uid then ui:notice("未检测到卡片",true); return end
        local s=ui:read("read")
        if s and s.uid==uid then display(s); ui:notice("读取成功") end
    end)
    write=ui:button(245,335,213,70,"写第 4 页",function()
        if not reader or not uid then ui:notice("未检测到卡片",true); return end
        if confirm~=uid or time.elapsed_ms(at)>=4000 then
            confirm,at=uid,time.millis()
            write:set_text("确认覆盖")
            write:set_style({bg_color=C.red,text_color=C.white})
            ui:notice("将用 EDU2 覆盖第 4 页，4 秒内确认",true)
            return
        end
        clear()
        local s=ui:read("write",uid)
        if s then
            display(s)
            local ok=s.uid==uid and s.data and s.data:sub(1,8)=="45445532"
            ui:notice(ok and "写入并读回成功" or "校验失败",not ok)
        end
    end,C.amber)
    ui:choices(84,{"读写卡","模拟卡"},function(i)
        clear()
        uid=nil
        display()
        if not ui:write(i==1 and "reader" or "emulate") then return false end
        reader=i==1
        read:set_flag("hidden",not reader)
        write:set_flag("hidden",not reader)
        title:set_text(reader and "请放置卡片" or "NDEF 网址")
        if not reader then first:set_text("https://espressif.com/esp-mosaico") end
        ui:notice(reader and "仅使用可覆盖的测试卡" or "靠近手机或读卡器")
    end)
    ui:notice("仅使用可覆盖的测试卡")
    return function()
        local s=ui:read()
        if not reader then
            if s and s.hit==1 then second:set_text("读卡器已访问") end
            return
        end
        if not s or s.uid~=uid or (at and time.elapsed_ms(at)>=4000) then
            if confirm then ui:notice("已取消写入") end
            clear()
            if not s or s.uid~=uid then display() end
            uid=s and s.uid
            title:set_text(uid or "请放置卡片")
        end
    end
end
return Lab.run("edu_nfc","双模 NFC",setup,70)
