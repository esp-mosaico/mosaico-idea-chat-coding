local Lab=mock.mosaico_lab
local button=Lab.button
function Lab:button(x,y,w,h,name,action,color)
    local b=button(self,x,y,w,h,name,action,color)
    local click=function() action(b) end
    buttons[name]=click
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
    check("edu_light_1",{click("22,128"),click("彩虹"),click("水波"),click("灯带 关"),click("P1 0%")},{"strip","pwm","pixels"})
    check("edu_light_2",{click("重力球"),click("蜡烛"),click("文字"),click("画笔"),click("亮度 50%")},{"pixels"})
    check("edu_power",{click("双 AA"),click("60 分钟")},{"chemistry"})
    check("edu_ir_env",{click("学习"),click("回放"),click("发送 10 / 20"),click("回环测试")},{"sensors","learn","replay","send","loopback"})
    check("edu_touch",{[3]=click("触控板"),[6]=function()
        assert(not operations.body_sampling)
        press("导通")
    end,[7]=click("重新校准"),[8]=click("导通"),[9]=click("钢琴")},{"tone","pixels","calibrate"})
    assert(operations.body_sampling==2)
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
