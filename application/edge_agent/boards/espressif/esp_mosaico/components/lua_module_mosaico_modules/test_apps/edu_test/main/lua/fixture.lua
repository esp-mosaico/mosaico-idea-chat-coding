-- Real LVGL, font, display and App sources. Use a virtual clock for repeatable hot-plug and
-- confirmation timing. The private require wrapper is local to the generated test chunk.
local group=args.group
local args={}
local mock,apps={},{}
local nativeRequire=require
local function require(name) return mock[name] or nativeRequire(name) end
local lv=nativeRequire("lvgl")
local now,step,script,buttons,left,right,changed,current,closed,missing,uid,operations,opened
local function board(slot,id,gen)
    return {slot=slot,education_app=id,generation=gen or 7,owner="free",presence=id and "present" or "absent",
            descriptor=id and {type_id=32,board_id=1}}
end
local function press(key)
    assert(buttons[key],"Missing control "..key)()
end
local function loading()
    for _,node in ipairs(assert(lv.inspect({max_nodes=8})).nodes) do
        if node.type=="spinner" and not node.hidden then return true end
    end
    return false
end
mock.lvgl=setmetatable({process_events=function()
    lv.process_events(0,8)
    now=now+120
    step=step+1
    assert(step<30,current.." failed to exit")
    if script[step] then script[step]() end
    if step==12 and current=="edu_hub" then press("返回") end
end},{__index=lv})
mock.time={millis=function() return now end,elapsed_ms=function(start) return now-start end}
mock.app={
    ready=function()
        assert(not loading(),"App reported ready on the loading screen")
        return true
    end,
    list=function()
        local entries={}
        for id in pairs(apps) do
            if id~=missing then entries[#entries+1]={app_id=id,run_mode="foreground",manage_mode="readonly"} end
        end
        return entries
    end
}
local function close() closed=closed+1; return true end
local pixels={edu_keypad=16,edu_knob=6,edu_light_1=16,edu_light_2=256,edu_touch=8}
local function record(op) operations[op]=(operations[op] or 0)+1 end
local touchMask,sampler,touchPad,firstPixel
local device={
    connected=function() return step<11 end,
    close=close,
    read=function(_,op,expected)
        if current=="edu_touch" and touchPad then return touchPad end
        if op then record(op) end
        if op=="write" then assert(uid and uid==expected) end
        return {mask=current=="edu_touch" and touchMask or step%4,down=step%2,position=step,pressed=0,mv=3111,level=70,state="idle",chemistry="Li",
                slope=-1,active=step%2,x=500,y=500,body=1,span=1,d1=1,d2=-1,charge=60,energy=2300,rpm=15,
                count=10,drive=0,speed=0,humidity=61,temperature=18.6,lux=300,uid=uid,data="45445532000000000000000000000000",
                pulses=operations.learn and 32 or nil}
    end,
    write=function(_,op,index,value)
        if op=="pixels" then
            assert(#index==pixels[current])
            if current=="edu_light_1" then firstPixel=index[1] end
            for _,v in ipairs(index) do
                assert(math.tointeger(v) and v>=0 and v<=(current=="edu_light_2" and 255 or 0xFFFFFF))
            end
        elseif op=="body_sampling" then
            assert(current=="edu_touch" and index==((operations.body_sampling or 0)==0 and 1 or 0))
        elseif op=="ring" then pixels.edu_knob=index
        elseif op=="servo" and args.slot=="right" then assert(index<2)
        elseif op=="drive" then assert(operations.mode and operations.mode>1)
        end
        record(op)
        return true
    end
}
mock.mosaico_modules={
    watch=function()
        assert(loading(),"hub started discovery without feedback")
        return {close=close,next=function()
            if changed then changed=false; return {} end
            return nil,{code="timeout"}
        end}
    end,
    list=function() return {left,right} end,
    get=function(slot) return slot=="left" and left or right end,
    rescan=function() return true end,
    open_education=function(slot,id,generation)
        assert(loading(),id.." opened the driver without feedback")
        local s=mock.mosaico_modules.get(slot)
        assert(s.generation==generation and id==current and s.education_app==id and s.owner=="free")
        opened=opened+1
        return device
    end
}
local function noop() return true end
mock.imu={new=function() return {read=function() return {accel={x=0,y=0,z=16384}} end,close=noop} end}
mock.audio={
    open_input=function() return {info=function() return {bytes_per_frame=2} end,read=function() return "pcm" end,close=noop} end,
    meter=function() return {push=function() return {rms=0.3} end,close=noop} end,
    sampler=function(config)
        local player={active={},config=config}
        function player:load(id,pcm)
            assert(#pcm<=config.sample_budget_bytes and #pcm%2==0)
            self.id,self.pcm=id,pcm
            return true
        end
        function player:start() self.started=true; return true end
        function player:trigger(id,opts)
            assert(self.started and id==self.id and opts.loop and opts.rate>=0.25 and opts.rate<=4)
            local voice={rate=opts.rate}
            self.active[voice]=true
            record("tone")
            return voice
        end
        function player:stop(voice)
            assert(self.active[voice])
            self.active[voice]=nil
            return true
        end
        function player:close()
            self.closed=true
            self.active={}
            return true
        end
        sampler=player
        return player
    end
}
mock.thread={ipc={buffer=function() return {close=noop} end}}
