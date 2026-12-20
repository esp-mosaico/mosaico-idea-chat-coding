local Lab = require("mosaico_lab")
local modules = require("mosaico_modules")
local time = require("time")
local app = require("app")
local C = Lab.colors
local titles = {
    edu_keypad="彩色按键",edu_knob="智能旋钮",edu_light_1="RGB 画板",edu_light_2="创意点阵",
    edu_power="电池实验室",edu_ir_env="环境与红外",edu_touch="触摸实验室",
    edu_motion="运动控制",edu_drive="驱动发电",edu_nfc="双模 NFC"
}
local function setup(ui,opt)
    local watcher=ui:keep(assert(modules.watch({initial=false})))
    local tiles,available={},{}
    local candidate,changed,seen,refresh
    local function installed()
        available={}
        for _,entry in ipairs(app.list() or {}) do
            if entry.run_mode=="foreground" and entry.manage_mode=="readonly" then available[entry.app_id]=true end
        end
    end
    local function choose(s)
        if not s or not available[s.education_app] or s.owner~="free" then return end
        local current=modules.get(s.slot)
        if not current or current.generation~=s.generation or current.owner~="free" or
           current.education_app~=s.education_app then return end
        ui.result.slot=s.slot
        ui.result.generation=s.generation
        ui.done=true
    end
    local function toggle(b)
        ui.result.automatic=not ui.result.automatic
        candidate,seen=nil,nil
        refresh()
        b:set_text(ui.result.automatic and "自动" or "手动")
        b:set_style({bg_color=ui.result.automatic and C.mint or C.amber})
    end
    ui:button(368,18,84,44,ui.result.automatic and "自动" or "手动",toggle,ui.result.automatic and C.mint or C.amber)
    for i,side in ipairs({"左槽   L","右槽   R"}) do
        local x=22+(i-1)*224
        ui:box(x,88,212,265)
        ui:label(x,108,212,side,C.muted)
        local tile={}
        tiles[i]=tile
        tile.name=ui:label(x,169,212,"检测中",C.white,true)
        tile.info=ui:label(x,218,212,"",C.blue)
        tile.button=ui:button(x+17,278,178,54,"等待插入",function() choose(tile.slot) end)
    end
    ui:button(22,372,436,48,"重新检测",function()
        installed()
        local ok,err=modules.rescan()
        if not ok then ui:notice(err.message,true); return end
        seen=nil
        refresh()
    end)
    local first,probing=true,false
    function refresh()
        local slots,err=modules.list()
        if not slots then candidate=nil; ui:notice(err.message,true); return end
        local connected,ready=0,0
        probing=false
        for i,s in ipairs(slots) do
            local t=tiles[i]
            local d=s.descriptor
            local name,info,action="等待插入","空闲","未连接"
            local enable=false
            if s.presence=="unknown" then
                probing=true
                name,info="检测中","读取插槽"
            elseif s.presence=="present" then
                name=titles[s.education_app] or (d and "其他子板" or "描述无效")
                info=d and string.format("0x%02X  /  ID %d",d.type_id,d.board_id) or "检查 EEPROM"
                if s.owner~="free" then action="已占用"
                elseif d and d.type=="touch_exp" and s.slot=="right" then
                    name,action="触摸实验室","请接左槽"
                elseif not s.education_app then action="暂不支持"
                elseif not available[s.education_app] then action="内置应用不可用"
                else
                    action,enable="打开",true
                    ready=ready+1
                end
                connected=connected+1
            end
            t.name:set_text(name)
            t.info:set_text(info)
            t.button:set_text(action)
            t.button:set_style({bg_color=enable and C.mint or C.soft,text_color=enable and C.ink or C.muted})
            t.slot=enable and s or nil
        end
        local single=connected==1 and ready==1 and (tiles[1].slot or tiles[2].slot)
        local key=single and (single.slot..single.generation) or false
        if key~=seen then
            candidate=single and ui.result.automatic and not (first and opt.resume) and single or nil
            changed=time.millis()
            seen=key
        end
        if first and opt.failed then ui:notice("打开失败，请检查子板后重试",true)
        elseif connected==2 then ui:notice("已连接两块子板，请选择一侧")
        elseif connected==0 then ui:notice("插入教育子板即可开始")
        else ui:notice(candidate and "正在识别子板" or "点击已连接的子板打开") end
        first=false
    end
    installed()
    refresh()
    return function()
        local event,err=watcher:next(0)
        if event or probing then
            refresh()
        elseif err and err.code~="timeout" then
            candidate=nil
            ui:notice(err.message,true)
        end
        if candidate and not probing and time.elapsed_ms(changed)>=320 then
            -- A second board can arrive after the last event was dequeued.
            local pending=candidate
            local slots=modules.list()
            local other=pending.slot=="left" and 2 or 1
            candidate=nil
            if slots and slots[other].presence=="absent" then choose(pending)
            else refresh() end
        end
    end
end
return Lab.run("edu_hub","教育子板",setup,40)
