local Lab=require("mosaico_lab")
local C=Lab.colors
local time=require("time")
local notes={262,294,330,349,392,440,494,523}
local states={"校准中","等待触摸","检测中","双点导通","单点或接地","信号不稳定","故障"}
local spans={"未知","相邻","间隔一点","首尾"}
local function setup(ui)
    local mode,previous=1,-1
    local bars,frame={},{}
    local audio,output,buf
    local x,y,px,py,start,lastTap,moved=225,268
    local opened=false
    local status=ui:label(18,152,444,"",C.blue)
    local detail=ui:label(22,338,436,"",C.muted)
    ui:box(22,192,436,134)
    local folder=ui:label(144,236,192,"文件夹",C.amber,true)
    local cursor=ui:box(x,y,14,14,C.mint,7)
    for i=1,8 do
        bars[i]=ui:box(25+(i-1)*54,378,48,42,C.soft,10)
        ui:label(25+(i-1)*54,386,48,tostring(i))
    end
    local function switch(i)
        if (mode==3)~=(i==3) and not ui:write("body_sampling",i==3 and 1 or 0) then
            return false
        end
        mode,previous=i,-1
        px,py,start,lastTap=nil,nil,nil,nil
        folder:set_flag("hidden",i==1)
        cursor:set_flag("hidden",i~=2)
        folder:set_text(opened and "已打开" or "文件夹")
        status:set_text(({"触摸 1 至 8 演奏","滑动移动，轻触选择","触摸两个金属触点"})[i])
        detail:set_text("")
        ui:notice(({"八个通道对应八个音符","双击文件夹打开或关闭","进入导通后请松开触点，等待校准完成"})[i])
    end
    ui:choices(84,{"钢琴","触控板","导通"},switch)
    local calibrate=ui:button(157,226,166,63,"重新校准",function()
        if ui:write("calibrate") then ui:notice("正在校准，请保持松开") end
    end)
    local function tone(i)
        if not output then
            audio=require("audio")
            buf=buf or ui:keep(assert(require("thread").ipc.buffer(2560)))
            output=ui:keep(assert(audio.open_output({sample_rate=16000,channels=1,bits=16})))
        end
        assert(audio.pcm.tone(buf,nil,{freq_hz=notes[i],gain=0.15}))
        assert(output:write(buf,2560,100))
    end
    local function mouse(s,now)
        if s.active==1 then
            if px then
                local dx,dy=s.x-px,s.y-py
                x=math.max(24,math.min(442,x+dx*0.4))
                y=math.max(195,math.min(310,y+dy*0.2))
                moved=moved+math.abs(dx)+math.abs(dy)
                cursor:set_pos(math.floor(x),math.floor(y))
            else start,moved=now,0 end
            px,py=s.x,s.y
        elseif px then
            px,py=nil,nil
            if moved<110 and time.elapsed_ms(start)<300 and x>=150 and x<330 and y>=220 and y<290 then
                if lastTap and time.elapsed_ms(lastTap)<550 then
                    opened,lastTap=not opened,nil
                    folder:set_text(opened and "已打开" or "文件夹")
                    detail:set_text(opened and "双击关闭" or "已关闭")
                else lastTap=now; detail:set_text("已选中") end
            else lastTap=nil; detail:set_text("") end
        end
    end
    local note=ui:label(30,240,420,"DO  RE  MI  FA  SOL  LA  SI  DO",C.mint,true)
    local function visibility()
        calibrate:set_flag("hidden",mode~=3)
        note:set_flag("hidden",mode~=1)
        folder:set_flag("hidden",mode~=2)
    end
    switch(1)
    visibility()
    return function(now)
        visibility()
        local s=ui:read()
        if not s then return end
        if mode==2 then mouse(s,now)
        elseif mode==3 then
            status:set_text(states[s.body+1].."   间距 "..spans[s.span+1])
            detail:set_text(string.format("D1  %+d mV       D2  %+d mV",s.d1,s.d2))
        end
        if s.mask==previous then return end
        for i=1,8 do
            local bit=1 << (i-1)
            local on=s.mask & bit~=0
            bars[i]:set_style({bg_color=on and "#247C70" or C.soft})
            frame[i]=on and Lab.wheel((i-1)*45) or 0
            if mode==1 and on and (previous<0 or previous & bit==0) then
                note:set_text(string.format("第 %d 键   %d Hz",i,notes[i]))
                if not pcall(tone,i) then ui:notice("音频不可用",true) end
            end
        end
        previous=s.mask
        ui:write("pixels",frame)
    end
end
return Lab.run("edu_touch","触摸实验室",setup,35)
