local Lab=require("mosaico_lab")
local C=Lab.colors
local time=require("time")
local function setup(ui)
    Lab.art.wreath(ui)
    local frame,dots={},{}
    local n,mode,previous=6,1
    local value=ui:label(110,180,260,"0",C.amber,true)
    local status=ui:label(124,223,232,"松开",C.muted)
    local function arrange()
        for i=1,8 do
            if not dots[i] then
                dots[i]=ui:box(0,0,30,30,C.tile,15)
                dots[i]:set_style({border_color=C.amber,border_width=2})
            end
            local a=(i-1)*math.pi*2/n
            dots[i]:set_pos(225+math.floor(111*math.sin(a)),196-math.floor(111*math.cos(a)))
            dots[i]:set_flag("hidden",i>n)
        end
        previous=nil
        frame={}
    end
    arrange()
    ui:button(16,189,80,46,"归零",function() ui:write("zero") end)
    ui:button(384,189,80,46,"6 灯",function(b)
        local nextN=14-n
        if ui:write("ring",nextN) then n=nextN; b:set_text(n.." 灯"); arrange() end
    end)
    local selectMode=ui:choices(368,{"指针","音量","调色","彩虹"},function(i) mode=i; previous=nil end)
    ui:notice("短按切换模式，按住 0.7 秒归零")
    local held,pressed
    return function(now)
        local s=ui:read()
        if not s then return end
        if s.pressed~=pressed then
            if held and s.pressed==0 then
                mode,previous=mode%4+1,nil
                selectMode(mode)
            end
            pressed=s.pressed
            held=pressed==1 and now or nil
            status:set_text(held and "按下" or "松开")
        end
        if held and time.elapsed_ms(held)>=700 then ui:write("zero"); held=nil end
        if previous==s.position and mode~=4 then return end
        previous=s.position
        value:set_text(string.format("%+d",s.position))
        for i=1,n do
            local c
            if mode==1 then c=i==s.position%n+1 and 0x48FFD1 or 0
            elseif mode==2 then c=i<=math.min(n,s.position) and Lab.wheel(135-i*15) or 0
            else c=Lab.wheel(mode==3 and s.position*8 or now//12+i*360/n) end
            frame[i]=c
            dots[i]:set_style({bg_color=c==0 and C.tile or string.format("#%06X",c)})
        end
        ui:write("pixels",frame)
    end
end
return Lab.run("edu_knob","智能旋钮",setup,24)
