local Lab=require("mosaico_lab")
local C=Lab.colors
local time=require("time")
local function setup(ui)
    Lab.art.forest(ui,72,84)
    local count,window,last=0,120
    local history={}
    local stats=ui:label(18,80,444,"读取电池",C.amber,true)
    local state=ui:label(20,118,440,"",C.white)
    local ctx,show=ui:canvas(22,165,436,132)
    local function plot()
        local lo,hi=math.huge,-math.huge
        local first=math.max(0,count-window)
        for i=first,count-1 do
            local v=history[i%720+1]
            lo,hi=math.min(lo,v),math.max(hi,v)
        end
        ctx.fillStyle=C.bg
        ctx:fillRect(0,0,436,132)
        ctx.fillStyle=C.tile
        ctx:fillRoundRect(0,0,436,132,14)
        ctx.strokeStyle=C.soft
        ctx.lineWidth=1
        for j=1,3 do ctx:line(0,j*33,436,j*33) end
        ctx.strokeStyle=C.mint
        ctx.fillStyle=C.mint
        ctx.lineWidth=2
        ctx:beginPath()
        local x,y
        for i=first,count-1 do
            x=430-424*(count-1-i)/(window-1)
            y=66-116*(history[i%720+1]-(lo+hi)/2)/math.max(50,hi-lo)
            if i==first then ctx:moveTo(x,y) else ctx:lineTo(x,y) end
        end
        ctx:stroke()
        ctx:fillCircle(x,y,6)
        ctx.fillStyle=C.amber
        ctx:fillCircle(x,y,4)
        show()
        ui:notice(string.format("每 5 秒记录     %d 至 %d mV",lo,hi))
    end
    ui:choices(312,{"10 分钟","30 分钟","60 分钟"},function(i)
        window=({120,360,720})[i]
        if count>0 then plot() end
    end)
    ui:choices(374,{"自动","Li-ion","双 AA"},function(i)
        if not ui:write("chemistry",i-1) then return false end
        last=nil
    end)
    return function(now)
        local s=ui:read()
        if not s then return end
        stats:set_text(string.format("%.3f V      %d%%",s.mv/1000,s.level))
        state:set_text(string.format("%s   %s   %+d mV/min",s.chemistry,s.state,s.slope))
        if not last or time.elapsed_ms(last)>=5000 then
            history[count%720+1]=s.mv
            count,last=count+1,now
            plot()
        end
    end
end
return Lab.run("edu_power","电池实验室",setup,500)
