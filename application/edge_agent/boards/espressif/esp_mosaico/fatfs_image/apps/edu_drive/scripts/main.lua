local Lab=require("mosaico_lab")
local C=Lab.colors
local function setup(ui)
    Lab.art.forest(ui,72,158)
    local armed,duty=false,300
    local voltage=ui:label(20,80,440,"读取中",C.amber,true)
    local energy=ui:label(22,119,436,"",C.white)
    local movement=ui:label(20,153,440,"",C.muted)
    local state=ui:label(20,189,440,"",C.amber)
    local selectMode
    local function harvest()
        armed=false
        if ui:write("mode",0) then
            selectMode(1)
            ui:notice("手摇发电，观察储能与转速")
            return true
        end
        return false
    end
    selectMode=ui:choices(243,{"发电","允许驱动"},function(i)
        if i==1 then return harvest() end
        if not ui:write("mode",1) then return false end
        armed=true
        ui:notice("点击正转或反转启动电机")
    end)
    harvest()
    ui:button(22,303,103,49,"30%",function(b)
        duty=duty%1000+100
        b:set_text((duty//10).."%")
    end)
    for i,name in ipairs({"反转","制动","正转"}) do
        ui:button(22+i*111,303,103,49,name,function()
            if not armed then ui:notice("请先选择允许驱动",true); return end
            if i==2 then ui:write("brake") else ui:write("drive",(i-2)*duty) end
        end)
    end
    ui:button(22,365,140,54,"计数清零",function() ui:write("zero") end)
    ui:button(174,365,284,54,"停止并发电",harvest,C.red)
    return function()
        local s=ui:read()
        if not s then return end
        voltage:set_text(string.format("%.3f V     %.0f%%",s.mv/1000,s.charge))
        energy:set_text(string.format("储能   %.1f mJ",s.energy))
        movement:set_text(string.format("转速 %.1f RPM      编码器 %d",s.rpm,s.count))
        state:set_text(s.drive==1 and string.format("驱动  %+.1f%%",s.speed/10) or "发电中")
    end
end
return Lab.run("edu_drive","驱动发电",setup,160)
