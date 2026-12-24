local Lab=require("mosaico_lab")
local C=Lab.colors
local time=require("time")
local function setup(ui)
    Lab.art.weather(ui)
    local values={}
    for i,name in ipairs({"温度","湿度","光照"}) do
        local x=22+(i-1)*148
        ui:label(x+49,101,62,name,C.muted)
        values[i]=ui:label(x,134,140,"--",C.cream,true)
    end
    local recent=ui:label(22,200,436,"等待 NEC 遥控信号",C.blue)
    local learned=ui:label(22,240,436,"尚未学习",C.muted)
    local learning,pulses,last
    local learn
    local function stop()
        if ui:write("cancel") then
            learning=nil
            learn:set_text("学习")
            learned:set_text("已取消")
        end
    end
    learn=ui:button(22,288,213,57,"学习",function()
        if learning then stop()
        elseif ui:write("learn") then
            learning,pulses=time.millis(),nil
            learn:set_text("取消")
            learned:set_text("请在 10 秒内按遥控器按键")
        end
    end,C.berry)
    ui:button(245,288,213,57,"回放",function()
        if not pulses then ui:notice("请先学习红外信号",true)
        elseif ui:write("replay") then ui:notice("已回放") end
    end)
    ui:button(22,360,213,57,"发送 10 / 20",function()
        if ui:write("send",0x10,0x20) then ui:notice("已发送 NEC 测试帧") end
    end)
    ui:button(245,360,213,57,"回环测试",function()
        if ui:write("loopback") then ui:notice("红外收发匹配") end
    end)
    ui:notice("学习结果仅在当前会话保留")
    return function(now)
        if learning and time.elapsed_ms(learning)>=10000 then stop() end
        local sample=not last or time.elapsed_ms(last)>=1000
        if sample then last=now end
        local s=ui:read(sample and "sensors" or nil)
        if not s then return end
        if s.temperature then
            values[1]:set_text(string.format("%.1f C",s.temperature))
            values[2]:set_text(string.format("%.1f%%",s.humidity))
            values[3]:set_text(string.format("%.0f lx",s.lux))
        end
        if s.address then recent:set_text(string.format("NEC   地址 %02X    指令 %02X",s.address,s.command)) end
        if s.pulses then
            pulses,learning=s.pulses,nil
            learn:set_text("学习")
            learned:set_text(string.format("已学习 %d 个脉冲",pulses))
        end
    end
end
return Lab.run("edu_ir_env","环境与红外",setup,50)
