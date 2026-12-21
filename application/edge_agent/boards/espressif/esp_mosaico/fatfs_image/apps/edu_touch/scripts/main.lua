local Lab=require("mosaico_lab")
local C=Lab.colors
local time=require("time")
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
local function setup(ui)
    local mode,previous=1,-1
    local bars,frame={},{}
    local play,stop=piano(ui)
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
        if i~=1 then stop() end
        mode,previous=i,-1
        px,py,start,lastTap=nil,nil,nil,nil
        folder:set_flag("hidden",i==1)
        cursor:set_flag("hidden",i~=2)
        folder:set_text(opened and "已打开" or "文件夹")
        status:set_text(({"触摸 1 至 8 演奏","滑动移动，轻触选择","触摸两个金属触点"})[i])
        detail:set_text("")
        ui:notice(({"按住延音，多个键可同时演奏","双击文件夹打开或关闭","进入导通后请松开触点，等待校准完成"})[i])
    end
    ui:choices(84,{"钢琴","触控板","导通"},switch)
    local calibrate=ui:button(157,226,166,63,"重新校准",function()
        if ui:write("calibrate") then ui:notice("正在校准，请保持松开") end
    end)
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
                    folder:set_text(opened and "已打开" or "文件夹")
                    detail:set_text(opened and "双击关闭" or "已关闭")
                else lastTap=now; detail:set_text("已选中") end
            else lastTap=nil; detail:set_text("") end
        end
    end
    local scale="DO  RE  MI  FA  SOL  LA  SI  DO"
    local note=ui:label(30,240,420,scale,C.mint,true)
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
        if not s then
            stop()
            previous=-1
            return
        end
        if mode==2 then mouse(s,now)
        elseif mode==3 then
            status:set_text(states[s.body+1].."   间距 "..spans[s.span+1])
            detail:set_text(string.format("D1  %+d mV       D2  %+d mV",s.d1,s.d2))
        end
        if s.mask==previous then return end
        if mode==1 then
            if not pcall(play,s.mask) then
                stop()
                ui:notice("音频不可用",true)
            end
        end
        local held,single={},nil
        for i,name in ipairs(notes) do
            local on=s.mask & (1 << (i-1))~=0
            bars[i]:set_style({bg_color=on and "#247C70" or C.soft})
            frame[i]=on and Lab.wheel((i-1)*45) or 0
            if mode==1 and on then
                held[#held+1]=name
                single=i
            end
        end
        if mode==1 then
            if #held==1 then
                note:set_text(string.format("第 %d 键   %s   %.1f Hz",single,held[1],hz[single]))
            else
                note:set_text(#held>0 and table.concat(held,"  ") or scale)
            end
        end
        previous=s.mask
        ui:write("pixels",frame)
    end
end
return Lab.run("edu_touch","触摸实验室",setup,10)
