local Lab=mock.mosaico_lab
local button=Lab.button
function Lab:button(x,y,w,h,name,action,color)
    local b=button(self,x,y,w,h,name,action,color)
    local click=function() action(b) end
    buttons[name]=click
    if name=="" and color then buttons[color]=click end
    buttons[x..","..y]=click
    return b
end

local function run(id,l,r,actions,opts,absent)
    current,script,args,missing=id,actions or {},opts or {},absent
    now,step,buttons,closed,operations,opened=0,0,{},0,{},0
    left,right=l or board("left"),r or board("right")
    uid,changed="01234567",false
    local result=apps[id]()
    assert(closed==(id=="edu_hub" and 1 or opened),id.." leaked its watcher or driver")
    return result
end

local function click(name) return function() press(name) end end
local function hub(l,r,actions,opts,missingId)
    return run("edu_hub",l,r,actions,opts,missingId).slot
end
if group=="hub" then
    local key=board("left","edu_keypad")
    local knob=board("right","edu_knob")
    assert(not hub())
    assert(hub(key)=="left")
    assert(hub(nil,nil,{function() right,changed=knob,true end})=="right")
    assert(not hub(key,knob))
    assert(not hub(key,nil,{function() right=knob end}))
    assert(hub(key,knob,{click("263,278")})=="right")
    assert(not hub(key,nil,nil,{resume=true}))
    assert(not hub(key,nil,nil,{automatic=false}))
    assert(not hub(key,nil,nil,nil,"edu_keypad"))
    assert(not hub(key,nil,{function() left=board("left","edu_keypad",8) end}))
    assert(not hub(key,nil,{function() left,changed=board("left"),true end}))
    assert(not hub(key,nil,{click("自动")}))
    key.owner="claimed"
    assert(not hub(key))
    key.owner,key.education_app="free",nil
    assert(not hub(key))
    key.descriptor=nil
    assert(not hub(key))
else
    local function check(id,actions,required,side)
        local l=side~="right" and board("left",id) or nil
        local r=side=="right" and board("right",id) or nil
        local result=run(id,l,r,actions,{slot=side or "left",generation=7})
        assert(not result.failed and opened==1 and step==11,id)
        for _,op in ipairs(required) do assert(operations[op],id.." missed "..op) end
    end
    check("edu_keypad",{click("清空"),click("4 x 4"),click("4 x 4")},{"pixels","layout"})
    check("edu_keypad",{},{},"right")
    assert(not operations.pixels)
    check("edu_knob",{click("6 灯"),click("调色"),click("彩虹"),click("归零")},{"ring","zero","pixels"})
    -- A swatch paints at the selected brightness. A second tap erases the same color.
    check("edu_light_1",{click("#FFCA24"),click("22,128"),
        function() assert(firstPixel==0x7F6512); press("22,128") end,
        function() assert(firstPixel==0); press("彩虹") end,
        click("水波"),click("灯带 关"),click("P1 0%")},{"strip","pwm","pixels"})
    check("edu_light_2",{click("重力球"),click("蜡烛"),click("文字"),click("画笔"),click("亮度 50%")},{"pixels"})
    check("edu_power",{click("双 AA"),click("60 分钟")},{"chemistry"})
    check("edu_ir_env",{click("学习"),click("回放"),click("发送 10 / 20"),click("回环测试")},{"sensors","learn","replay","send","loopback"})
    -- Check each key against concert pitch, including the native Q16 rate rounding.
    local keys={}
    touchMask=1
    for i,expected in ipairs({523.251,587.330,659.255,698.456,783.991,880,987.767,1046.502}) do
        keys[i]=function()
            local v=assert(next(sampler.active))
            assert(not next(sampler.active,v) and operations.tone==i)
            local rate=math.floor(v.rate*65536+0.5)/65536
            local freq=rate*sampler.config.sample_rate/(#sampler.pcm/2)
            assert(math.abs(freq-expected)<0.01,"wrong pitch on key "..i)
            touchMask=i<8 and 1 << i or 0
        end
    end
    keys[9]=function()
        assert(not next(sampler.active))
        touchMask=0xff
    end
    keys[10]=function()
        local count=0
        for _ in pairs(sampler.active) do count=count+1 end
        assert(count==8,"full chord lost notes")
    end
    check("edu_touch",keys,{"tone","pixels"})
    assert(sampler.closed)
    -- The sample must contain a single complete cycle rather than silence or an octave.
    local rises,last=0,0
    for sample in string.gmatch(sampler.pcm,"..") do
        local value=string.unpack("<i2",sample)
        if value>0 and last<=0 then rises=rises+1 end
        last=value
    end
    assert(rises==1)
    touchMask=0x11
    local firstPlayer
    check("edu_touch",{[2]=function()
        firstPlayer=sampler
        assert(operations.tone==2 and sampler.config.max_voices>=8)
        touchMask=0x10
    end,[3]=function()
        local held=assert(next(sampler.active))
        assert(not next(sampler.active,held) and operations.tone==2)
        press("触控板")
        assert(firstPlayer.closed)
    end,[6]=function()
        assert(not operations.body_sampling)
        press("导通")
    end,[7]=click("重新校准"),[8]=click("导通"),[9]=function()
        assert(operations.tone==2)
        press("钢琴")
    end},{"tone","pixels","calibrate"})
    assert(operations.body_sampling==2 and operations.tone==3 and sampler.closed)
    touchMask=nil

    -- Exercise the left-slot pad through the real LVGL cursor, independent of its speed.
    local box,cursor=Lab.box
    function Lab:box(x,y,w,h,color,r)
        local obj=box(self,x,y,w,h,color,r)
        if color==Lab.colors.mint then cursor=obj end
        return obj
    end
    local function position()
        assert(cursor and not cursor:has_flag("hidden"),"touchpad cursor not visible")
        cursor:update_layout()
        return cursor:get_pos()
    end
    local function sign(n) return n==0 and 0 or n>0 and 1 or -1 end
    local x,y
    local function moved(dx,dy,direction)
        local nx,ny=position()
        assert(sign(nx-x)==dx and sign(ny-y)==dy,"wrong cursor motion: "..direction)
        x,y=nx,ny
    end
    -- The raw x and y fields are column and row positions, respectively.
    touchPad={mask=0,active=0,x=500,y=500}
    check("edu_touch",{
        function() press("触控板"); touchPad.active=1 end,
        function() x,y=position(); touchPad.y=400 end,
        function() moved(1,0,"right"); touchPad.y=500 end,
        function() moved(-1,0,"left"); touchPad.x=600 end,
        function() moved(0,1,"down"); touchPad.x=500 end,
        function() moved(0,-1,"up"); touchPad.active=0 end,
        function() touchPad.active,touchPad.x,touchPad.y=1,200,800 end,
        function() moved(0,0,"new contact"); touchPad.x,touchPad.y=300,700 end,
        function() moved(1,1,"down and right") end
    },{"pixels"})
    Lab.box,touchPad=box,nil

    check("edu_motion",{function() assert(not operations.motor and not operations.servo); press("双电机") end,
        click("正转"),click("制动"),click("舵机 1"),click("摆动"),click("全部停止")},{"motor","brake","servo","stop"},"right")
    check("edu_drive",{click("反转"),function() assert(not operations.drive); press("允许驱动") end,
        click("正转"),click("停止并发电"),click("计数清零")},{"mode","drive","zero"})
    check("edu_nfc",{click("写第 4 页"),function() uid="89ABCDEF" end,click("写第 4 页"),
        function() assert(not operations.write); press("模拟卡") end,click("读写卡"),click("读取 4 至 7 页"),
        click("写第 4 页"),click("写第 4 页")},{"emulate","reader","read","write"})
    assert(operations.write==1)
    local result=run("edu_keypad",board("left","edu_keypad",10),nil,nil,{slot="left",generation=9})
    assert(result.failed and opened==0)
end
return "passed"
