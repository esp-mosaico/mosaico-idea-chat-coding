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
local function keyX(i) return 26+(i-1)*54 end

-- The same eight physical contacts become numbered ornaments outside Piano.
local function keyboard(ui,lights)
    local solfege={"DO","RE","MI","FA","SOL","LA","SI","DO"}
    local keys={}
    for i,name in ipairs(solfege) do
        local x=keyX(i)
        ui:box(x+18,355,13,12,C.amber,3)
        local key=ui:box(x,351,49,69,C.cream,9)
        local number=lv.label(key,{x=0,y=2,w=49,text=tostring(i),style={font=ui.title,text_align="center"}})
        local syllable=lv.label(key,{x=0,y=37,w=49,text=name,style={font=ui.body,text_align="center",text_color=C.teal}})
        keys[i]={key=key,number=number,syllable=syllable}
    end
    return function(i,on,pianoMode)
        local k=keys[i]
        lights[i]:set_flag("hidden",not on)
        local color=pianoMode and C.cream or (i%2==0 and C.teal or C.berry)
        k.key:set_pos(keyX(i),pianoMode and (on and 355 or 351) or 362)
        if k.piano~=pianoMode then
            k.piano=pianoMode
            k.key:set_height(pianoMode and 69 or 49)
            k.key:set_style({radius=pianoMode and 9 or 25,border_width=pianoMode and 0 or 1,
                border_color=C.amber,shadow_color="#CA9E69",shadow_width=1,shadow_opa=pianoMode and 255 or 0})
            k.number:set_pos(0,pianoMode and 2 or 5)
            k.syllable:set_flag("hidden",not pianoMode)
        end
        k.key:set_style({bg_color=on and "#FFCB50" or color,shadow_offset_y=on and 0 or 4})
        k.number:set_style({text_color=(on or pianoMode) and C.pine or C.white})
    end
end

local function setup(ui)
    local mode,previous=1,-1
    local frame,tabs={},{}
    local play,stop=piano(ui)
    local x,y,px,py,start,lastTap,moved=225,268
    local opened=false
    local body,span,d1,d2
    local lightKey=keyboard(ui,Lab.art.piano(ui))
    local pad=ui:box(22,192,436,134,C.bg,18)
    pad:set_style({bg_opa=150,border_color=C.muted,border_width=2})
    local tab=ui:box(157,212,55,22,C.amber,8)
    local target=ui:box(150,220,180,70,C.berry,12)
    target:set_style({border_width=2,border_color=C.amber})
    local ribbon=ui:box(171,222,10,66,C.amber,0)
    local folder=ui:label(184,239,139,"",C.cream)
    local cursor=ui:box(x,y,14,14,C.mint,7)
    cursor:set_style({border_color=C.white,border_width=2,outline_color=C.bg,outline_width=2})
    local panel=ui:box(105,162,270,145,C.bg,20)
    panel:set_style({bg_opa=218,border_width=1,border_color="#598481"})
    local calibrate=ui:button(159,242,162,48,"重新校准",function()
        if ui:write("calibrate") then ui:notice("正在校准，请保持松开") end
    end,C.amber)
    local status=ui:label(104,165,272,"",C.cream)
    local detail=ui:label(102,203,276,"",C.muted)
    local padHint="滑动移动，轻触选择"
    local note=ui:label(108,172,264,"",C.amber,true)
    local caption=ui:label(108,212,264,"",C.cream)
    local function updateFolder()
        target:set_style({bg_color=opened and C.teal or C.berry})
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
            b:set_style({bg_color=C.berry,bg_opa=n==i and 255 or 0,radius=23,border_width=0,
                text_color=n==i and C.white or C.muted})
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
