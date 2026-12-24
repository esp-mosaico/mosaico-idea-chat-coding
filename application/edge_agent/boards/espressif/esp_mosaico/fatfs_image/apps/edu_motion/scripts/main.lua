local Lab=require("mosaico_lab")
local C=Lab.colors
local function setup(ui)
    Lab.art.trim(ui,74)
    local channels=ui.slot=="left" and 4 or 2
    local motor,duty,servo=1,300,1
    local angles={90,90,90,90}
    local sweep,step=false,3
    local status=ui:label(22,73,436,"电机已停止",C.mint)
    ui:choices(108,{"电机 A","电机 B","双电机"},function(i) motor=i end)
    local function run(direction)
        -- Stop both before changing the selected bridge. A partial failure must not leave A running.
        if not ui:write("stop") then return end
        for i=1,2 do
            if motor==3 or motor==i then
                local ok
                if direction==0 then ok=ui:write("brake",i-1)
                else ok=ui:write("motor",i-1,direction*duty) end
                if not ok then ui:write("stop"); status:set_text("启动失败"); return end
            end
        end
        local name=({"A","B","A + B"})[motor]
        status:set_text(name..(direction==0 and " 制动" or string.format("   %+d%%",direction*duty//10)))
    end
    ui:button(22,166,103,50,"30%",function(b)
        duty=duty%1000+100
        b:set_text((duty//10).."%")
    end)
    for i,name in ipairs({"反转","制动","正转"}) do
        ui:button(22+i*111,166,103,50,name,function() run(i-2) end)
    end
    local angle=ui:label(135,239,204,"目标 90 度",C.amber)
    local sweepButton
    local function haltSweep()
        sweep=false
        sweepButton:set_text("摆动")
    end
    local function setAngle(value)
        value=math.max(0,math.min(value,180))
        if ui:write("servo",servo-1,value) then
            angles[servo]=value
            angle:set_text(value.." 度")
        else haltSweep() end
    end
    ui:button(22,229,112,47,"舵机 1",function(b)
        haltSweep()
        servo=servo%channels+1
        b:set_text("舵机 "..servo)
        angle:set_text("目标 "..angles[servo].." 度")
    end)
    ui:button(345,229,112,47,"释放",function()
        haltSweep()
        if ui:write("servo",servo-1,-1) then angle:set_text("已释放") end
    end)
    for i,name in ipairs({"-15","回中","+15"}) do
        ui:button(22+(i-1)*111,288,103,50,name,function()
            haltSweep()
            setAngle(i==2 and 90 or angles[servo]+15*(i-2))
        end)
    end
    sweepButton=ui:button(355,288,103,50,"摆动",function(b)
        sweep=not sweep
        b:set_text(sweep and "暂停" or "摆动")
    end)
    ui:button(22,357,436,60,"全部停止",function()
        haltSweep()
        local ok=ui:write("stop")
        for j=1,channels do ok=ui:write("servo",j-1,-1) and ok end
        status:set_text(ok and "电机已停止" or "请检查输出")
        angle:set_text(ok and "已释放" or "停止失败")
    end,C.red)
    ui:notice(channels==2 and "右槽保留串口，仅支持舵机 1 和 2" or "选择速度后，点击正转或反转生效")
    return function()
        if not sweep then return end
        if angles[servo]>=180 then step=-3 elseif angles[servo]<=0 then step=3 end
        setAngle(angles[servo]+step)
    end
end
return Lab.run("edu_motion","运动控制",setup,50)
