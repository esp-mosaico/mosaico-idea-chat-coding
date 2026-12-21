local Lab=require("mosaico_lab")
local C=Lab.colors
local time=require("time")
local lv=require("lvgl")
local SAMPLE_RATE,MAX_PLAYBACK_RATE=16000,4
local PIANO=1
local OCTAVE=5
local notes={"C","D","E","F","G","A","B","C"}
local hz={}
for i,semitones in ipairs({0,2,4,5,7,9,11,12}) do
    local midi=12*(OCTAVE+1)+semitones
    notes[i]=notes[i]..(OCTAVE+semitones//12)
    hz[i]=440*2^((midi-69)/12)
end
-- Use the longest cycle that keeps the highest key within the sampler's rate limit.
local CYCLE_FRAMES=math.floor(SAMPLE_RATE*MAX_PLAYBACK_RATE/hz[#hz])

-- One seamless period of the BSP piano waveform. The native sampler advances
-- each key independently, so UI polling cannot reset its phase or pitch.
local function pianoCycle()
    local pcm={}
    for frame=0,CYCLE_FRAMES-1 do
        local phase=2*math.pi*frame/CYCLE_FRAMES
        local sample=math.sin(phase)+0.32*math.sin(2*phase)
        pcm[frame+1]=string.pack("<i2",math.floor(0.15*32767*sample+0.5))
    end
    return table.concat(pcm)
end

local function piano(ui)
    local player,voices=nil,{}
    local function close()
        if player then
            player:close()
            player,voices=nil,{}
        end
    end
    ui:keep({close=close})

    local function play(mask)
        if not player then
            if mask==0 then return end
            local cycle=pianoCycle()
            player=assert(require("audio").sampler({sample_rate=SAMPLE_RATE,max_voices=#notes,
                sample_budget_bytes=#cycle,attack_ms=4,limit_threshold=0.8}))
            assert(player:load(PIANO,cycle))
            assert(player:start())
        end
        -- Retire released keys before adding new ones, even at full polyphony.
        for i,voice in pairs(voices) do
            if mask & (1 << (i-1))==0 then
                assert(player:stop(voice))
                voices[i]=nil
            end
        end
        for i,freq in ipairs(hz) do
            if mask & (1 << (i-1))~=0 and not voices[i] then
                voices[i]=assert(player:trigger(PIANO,{loop=true,rate=freq*CYCLE_FRAMES/SAMPLE_RATE}))
            end
        end
    end
    return play,close
end

local states={"校准中","等待触摸","检测中","双点导通","单点或接地","信号不稳定","故障"}
local spans={"未知","相邻","间隔一点","首尾"}
local P={pine="#093B3B",night="#092D38",ice="#C5F1E7",cream="#FFF5D9",
    gold="#FFDA81",red="#C63348",snow="#FFFEF3",teal="#126559"}
local function keyX(i) return 26+(i-1)*54 end

-- Render the header and landscape separately to bound temporary memory.
-- LVGL copies each strip before its drawing surface closes.
local function paintStrip(ui,top,height)
    -- Native canvas allocation counts against the VM limit but cannot trigger a GC.
    collectgarbage("collect")
    local canvas <close> = require("display").OffscreenCanvas(480,height,{format="rgb565"})
    local g=canvas:getContext("2d")
    g:translate(0,-top)
    local function dot(c,x,y,r)
        g.fillStyle=c
        g:fillCircle(x,y,r)
    end
    local function box(c,x,y,w,h,r)
        g.fillStyle=c
        g:fillRoundRect(x,y,w,h,r or 0)
    end
    local function poly(c,...)
        g.fillStyle=c
        g:fillPolygon({...})
    end
    local function line(c,w,x,y,a,b)
        g.strokeStyle,g.lineWidth=c,w
        g:line(x,y,a,b)
    end
    local function sparkle(x,y,r)
        poly(P.gold,x,y-r,x+1,y-1,x+r,y,x+1,y+1,x,y+r,x-1,y+1,x-r,y,x-1,y-1)
    end
    local sky=g:createLinearGradient(0,0,0,316)
    sky:addColorStop(0,P.pine)
    sky:addColorStop(0.55,"#10364B")
    sky:addColorStop(0.8,"#28617A")
    sky:addColorStop(1,"#80CED0")
    g.fillStyle=sky
    g:fillRect(0,top,480,height)
    g.lineCap="round"

    local image=lv.image(ui.screen,{x=0,y=top,w=480,h=height,flags={clickable=false}})
    local function publish()
        assert(image:set_pixels(canvas))
        image:move_background()
    end
    local bulbs={"#FFB348","#FF6561","#54DAB1",P.gold}
    if top==0 then
        -- Holly sprigs on either side of the title.
        for _,d in ipairs({-1,1}) do
            local x=240+87*d
            poly("#4EC49B",x,40,x+3*d,31,x+7*d,32,x+14*d,24,x+14*d,35,x+18*d,37,x+8*d,42)
            poly("#22976F",x,41,x+15*d,40,x+14*d,44,x+21*d,49,x+10*d,49,x+6*d,53)
            dot(P.red,x+4*d,45,4)
            dot("#FF5C55",x,39,4)
            dot(P.cream,x-1,38,1)
        end
        dot(P.teal,376,40,6)
        dot("#75F6C0",376,40,3)
        box("#062832",20,72,440,54,26)
        -- The large bulbs sit directly above their matching keys.
        local lights={}
        for n=0,1 do
            local x=24+n*216
            g.strokeStyle,g.lineWidth="#051F2B",2
            g:beginPath()
            g:moveTo(x,126)
            g:quadraticCurveTo(x+108,162,x+216,126)
            g:stroke()
            for j=0,7 do
                local t=j/8
                local a,b=x+27*j,126+72*t*(1-t)
                local c=bulbs[(j+n*2)%4+1]
                line(P.night,3,a,b,a,b+6)
                g.globalAlpha=0.16
                dot(c,a,b+7,9)
                g.globalAlpha=1
                dot(c,a,b+7,j%2==1 and 5 or 3)
                dot(P.snow,a-1,b+6,1)
                if j%2==1 then
                    local lamp=ui:box(a-4,math.floor(b+3),8,8,P.snow,4)
                    lamp:set_style({shadow_width=15,shadow_spread=4,shadow_color=P.gold,shadow_opa=232})
                    lamp:set_flag("hidden",true)
                    lights[#lights+1]=lamp
                end
            end
        end
        dot(P.gold,456,133,3)
        publish()
        return lights
    end

    for i=1,84 do
        local x,y=(i*137)%480,158+(i*i*7+i*13)%141
        if x<115 or x>365 or y>249 then
            dot(i%3==0 and P.cream or "#96C9D6",x,y,i%4==0 and 2 or 1)
        end
    end
    sparkle(122,177,6)
    sparkle(355,193,5)
    sparkle(450,165,6)
    sparkle(22,211,5)
    sparkle(182,263,4)
    sparkle(308,252,5)

    -- Layered pines and a chalet with a snow-covered roof.
    local function fir(x,y,h,c)
        for j=1,3 do
            local w=h*(0.08+0.055*j)
            local b=y-h*(3-j)*0.24
            poly(c,x,b-h*0.54,x-w,b,x+w,b)
        end
    end
    for i=0,20 do
        fir(i*25,310,28+(i*31)%36,"#387888")
    end
    local function drift(c,left,x,y,right)
        g.fillStyle=c
        g:beginPath()
        g:moveTo(0,left)
        g:quadraticCurveTo(x,y,480,right)
        g:lineTo(480,340)
        g:lineTo(0,340)
        g:closePath()
        g:fill()
    end
    drift("#AFDCE0",312,220,263,310)
    for _,x in ipairs({-4,37,105,137,167,309,325,361,459,480}) do
        fir(x,311,35+x%31,"#174F5B")
        fir(x,290,15+x%12,"#8AC9CF")
    end
    box("#983A38",205,263,10,22,1)
    box(P.snow,203,261,14,5,2)
    box("#88423B",195,280,87,30,2)
    poly("#B24340",187,285,207,266,257,266,285,285)
    line(P.snow,6,188,284,207,265)
    line(P.snow,6,207,265,257,265)
    line(P.ice,4,189,285,234,285)
    poly("#AB5543",230,310,230,282,257,262,283,282,283,310)
    line(P.snow,6,226,285,257,260)
    line(P.snow,6,257,260,287,285)
    dot(P.gold,257,278,4)
    box("#512D39",250,288,14,22,3)
    for _,x in ipairs({200,215,234,269}) do
        box(P.gold,x,290,9,11,1)
        line("#B7643C",1,x+4,290,x+4,301)
        line("#B7643C",1,x,295,x+9,295)
    end
    drift("#D8F1E9",329,380,277,307)
    drift(P.snow,308,204,293,348)
    drift("#E2F4EE",338,348,308,321)

    -- Snow-laden boughs, baubles and a gold star.
    box("#9C5042",59,275,14,36)
    for j=0,3 do
        local y,w=294-j*23,61-j*11
        local function branch(c,b)
            poly(c,66,y-55,66-w,b-8,66-w*0.64,b-10,66-w*0.73,b-3,56,b-5,66,b,
                79,b-6,66+w*0.72,b-3,66+w*0.65,b-10,66+w,b-8)
        end
        branch("#B8DFDA",y+5)
        branch(P.snow,y+2)
        branch(j%2==0 and "#0C6854" or "#108360",y-3)
        for i=-1,1 do
            local x,b=66+w*i*0.47,y-15-i*i*5
            local c=bulbs[(i+j)%3+1]
            dot(c,x,b,4)
            dot(P.snow,x-1,b-1,1.3)
        end
    end
    poly(P.gold,66,156,76,187,50,168,82,168,56,187)
    sparkle(66,172,6)
    local function parcel(x,y,w,h,c,ribbon)
        box(c,x,y,w,h,3)
        box(c,x-2,y,w+4,7,2)
        local a=x+w/2
        box(ribbon,a-3,y,6,h)
        for _,d in ipairs({-1,1}) do
            line(ribbon,3,a,y,a+7*d,y-6)
            dot(ribbon,a+7*d,y-5,4)
        end
    end
    parcel(25,298,29,19,P.gold,P.red)
    parcel(68,285,34,33,P.red,P.gold)
    parcel(55,304,23,16,"#2A9E84",P.cream)

    -- A snowman in a berry-red stocking cap.
    line("#6B4140",4,382,282,356,256)
    line("#6B4140",4,360,260,351,261)
    line("#6B4140",4,432,280,458,267)
    line("#6B4140",4,451,271,453,262)
    dot("#BCE2EA",407,281,37)
    dot(P.snow,403,277,34)
    dot("#BCE2EA",405,226,31)
    dot(P.snow,402,224,29)
    box(P.red,376,250,57,11,6)
    box("#E74645",383,253,12,33,4)
    box(P.gold,383,275,12,4,1)
    for _,x in ipairs({390,410}) do dot(P.night,x,224,3) end
    for _,x in ipairs({383,419}) do dot("#FFB5A3",x,234,4) end
    poly("#FF8A39",399,227,399,235,381,231)
    for i=-2,2 do dot(P.night,401+4*i,242-i*i,1.5) end
    for i=0,2 do dot(P.night,409,271+i*13,3) end
    poly(P.red,374,206,395,175,418,171,446,197,425,191,434,208)
    dot("#DE3444",404,192,20)
    line(P.snow,12,375,206,433,209)
    dot(P.snow,445,197,10)

    publish()
end

-- The same eight physical contacts become numbered ornaments outside Piano.
local function keyboard(ui,lights)
    local solfege={"DO","RE","MI","FA","SOL","LA","SI","DO"}
    local keys={}
    for i,name in ipairs(solfege) do
        local x=keyX(i)
        ui:box(x+18,355,13,12,P.gold,3)
        local key=ui:box(x,351,49,69,P.cream,9)
        local number=lv.label(key,{x=0,y=2,w=49,text=tostring(i),style={font=ui.title,text_align="center"}})
        local syllable=lv.label(key,{x=0,y=37,w=49,text=name,style={font=ui.body,text_align="center",text_color=P.teal}})
        keys[i]={key=key,number=number,syllable=syllable}
    end
    return function(i,on,pianoMode)
        local k=keys[i]
        lights[i]:set_flag("hidden",not on)
        local color=pianoMode and P.cream or (i%2==0 and P.teal or P.red)
        k.key:set_pos(keyX(i),pianoMode and (on and 355 or 351) or 362)
        if k.piano~=pianoMode then
            k.piano=pianoMode
            k.key:set_height(pianoMode and 69 or 49)
            k.key:set_style({radius=pianoMode and 9 or 25,border_width=pianoMode and 0 or 1,
                border_color=P.gold,shadow_color="#CA9E69",shadow_width=1,shadow_opa=pianoMode and 255 or 0})
            k.number:set_pos(0,pianoMode and 2 or 5)
            k.syllable:set_flag("hidden",not pianoMode)
        end
        k.key:set_style({bg_color=on and "#FFCB50" or color,shadow_offset_y=on and 0 or 4})
        k.number:set_style({text_color=(on or pianoMode) and P.pine or P.snow})
    end
end

local function setup(ui)
    local mode,previous=1,-1
    local frame,tabs={},{}
    local play,stop=piano(ui)
    local x,y,px,py,start,lastTap,moved=225,268
    local opened=false
    local body,span,d1,d2
    ui.screen:set_style({bg_color=P.night})
    local lights=paintStrip(ui,0,156)
    paintStrip(ui,156,184)
    local lightKey=keyboard(ui,lights)
    local pad=ui:box(22,192,436,134,P.night,18)
    pad:set_style({bg_opa=150,border_color=P.ice,border_width=2})
    local tab=ui:box(157,212,55,22,P.gold,8)
    local target=ui:box(150,220,180,70,P.red,12)
    target:set_style({border_width=2,border_color=P.gold})
    local ribbon=ui:box(171,222,10,66,P.gold,0)
    local folder=ui:label(184,239,139,"",P.cream)
    local cursor=ui:box(x,y,14,14,C.mint,7)
    cursor:set_style({border_color=P.snow,border_width=2,outline_color=P.night,outline_width=2})
    local panel=ui:box(105,162,270,145,P.night,20)
    panel:set_style({bg_opa=218,border_width=1,border_color="#598481"})
    local calibrate=ui:button(159,242,162,48,"重新校准",function()
        if ui:write("calibrate") then ui:notice("正在校准，请保持松开") end
    end,P.gold)
    local status=ui:label(104,165,272,"",P.cream)
    local detail=ui:label(102,203,276,"",P.ice)
    local padHint="滑动移动，轻触选择"
    local note=ui:label(108,172,264,"",P.gold,true)
    local caption=ui:label(108,212,264,"",P.cream)
    local function updateFolder()
        target:set_style({bg_color=opened and P.teal or P.red})
        folder:set_text(opened and "已打开" or "礼物文件夹")
    end
    local function switch(i)
        if (mode==3)~=(i==3) and not ui:write("body_sampling",i==3 and 1 or 0) then
            return false
        end
        if i~=1 then stop() end
        mode,previous=i,-1
        body,span,d1,d2=nil,nil,nil,nil
        px,py,start,lastTap=nil,nil,nil,nil
        for n,b in ipairs(tabs) do
            b:set_style({bg_color=P.red,bg_opa=n==i and 255 or 0,radius=23,
                text_color=n==i and P.snow or P.ice})
        end
        note:set_flag("hidden",i~=1)
        caption:set_flag("hidden",i~=1)
        for _,obj in ipairs({pad,tab,target,ribbon,folder,cursor}) do obj:set_flag("hidden",i~=2) end
        for _,obj in ipairs({panel,calibrate}) do obj:set_flag("hidden",i~=3) end
        updateFolder()
        status:set_pos(104,i==2 and 163 or 172)
        status:set_text(i==2 and padHint or "")
        detail:set_text("")
        ui:notice(({"按住延音，同时触摸可演奏和弦","双击礼物文件夹打开或关闭","松开金属触点，校准后再触摸"})[i])
        ui.footer:set_style({text_color=P.ice})
    end
    for i,name in ipairs({"钢琴","触控板","导通"}) do
        tabs[i]=ui:button(24+(i-1)*144,76,144,46,name,function() switch(i) end)
    end
    local function mouse(s,now)
        if s.active==1 then
            if px then
                -- In the left slot, rows (s.y) decrease to the right and columns (s.x) increase downward.
                local dx,dy=py-s.y,s.x-px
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
                    updateFolder()
                    status:set_text(opened and "已打开，双击关闭" or "已关闭，双击打开")
                else lastTap=now; status:set_text("已选中，再次轻触确认") end
            else lastTap=nil; status:set_text(padHint) end
        end
    end
    local function showNotes(held,single)
        if #held==0 then
            note:set_text("圣诞快乐")
            caption:set_text("轻触 1 至 8 键演奏")
        elseif #held==1 then
            note:set_text(held[1])
            caption:set_text(string.format("第 %d 键    %.1f Hz",single,hz[single]))
        elseif #held<=4 then
            note:set_text(table.concat(held,"  "))
            caption:set_text("和弦")
        else
            note:set_text(table.concat(held,"  ",1,4))
            caption:set_text(table.concat(held,"  ",5))
        end
    end
    switch(1)
    return function(now)
        local s=ui:read()
        if not s then
            stop()
            previous=-1
            return
        end
        if mode==2 then mouse(s,now)
        elseif mode==3 then
            if body~=s.body or span~=s.span then
                body,span=s.body,s.span
                status:set_text(states[body+1]..(span==0 and "" or "  ·  "..spans[span+1]))
            end
            if d1~=s.d1 or d2~=s.d2 then
                d1,d2=s.d1,s.d2
                detail:set_text(string.format("D1 %+d mV   D2 %+d mV",d1,d2))
            end
        end
        if s.mask==previous then return end
        if mode==1 and not pcall(play,s.mask) then
            stop()
            ui:notice("音频不可用",true)
        end
        local held,single={},nil
        for i,name in ipairs(notes) do
            local bit=1 << (i-1)
            local on=s.mask & bit~=0
            if previous<0 or (previous ~ s.mask) & bit~=0 then lightKey(i,on,mode==1) end
            frame[i]=on and Lab.wheel((i-1)*45) or 0
            if mode==1 and on then
                held[#held+1]=name
                single=i
            end
        end
        if mode==1 then showNotes(held,single) end
        previous=s.mask
        ui:write("pixels",frame)
    end
end
return Lab.run("edu_touch","触摸实验室",setup,10)
