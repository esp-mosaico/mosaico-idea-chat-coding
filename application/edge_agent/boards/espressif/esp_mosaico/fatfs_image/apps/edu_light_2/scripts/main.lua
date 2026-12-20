local Lab=require("mosaico_lab")
local C=Lab.colors
local letters={{31,16,16,30,16,16,31},{15,16,16,14,1,1,30},{30,17,17,30,16,16,16}}
local function setup(ui)
    local ctx,show,image=ui:canvas(22,76,256,256)
    local frame,shades,paint={},{},{}
    local x,y,vx,vy=7,7,0,0
    local mode,lit,level=1,true,2
    local imu,input,meter,bytes
    local function release()
        for _,h in pairs({input,meter,imu}) do pcall(h.close,h) end
        imu,input,meter=nil,nil,nil
    end
    ui:keep({close=release})
    local function sensors()
        imu=assert(require("imu").new({device="imu_sensor"}))
        if mode==3 then
            local audio=require("audio")
            input=assert(audio.open_input())
            local format=input:info()
            bytes=512*format.bytes_per_frame
            meter=assert(audio.meter(format))
        end
    end
    local hints={"16 x 16 灰度点阵","倾斜主板移动小球","吹气熄灭，摇动点亮","滚动显示 ESP","点击方格绘制，再点一次擦除"}
    local modes={}
    local function switch(i)
        release()
        mode,lit=i,true
        for j,b in ipairs(modes) do b:set_style({bg_color=i==j and C.mint or C.soft,text_color=i==j and C.ink or C.white}) end
        ui:notice(hints[i])
        if (mode==2 or mode==3) and not pcall(sensors) then
            ui:notice("传感器或麦克风不可用",true)
        end
    end
    for i,name in ipairs({"波纹","重力球","蜡烛","文字","画笔"}) do
        modes[i]=ui:button(292,76+(i-1)*43,166,39,name,function() switch(i) end)
    end
    image:set_flag("clickable",true)
    image:on("clicked",function(e)
        if not e.x or not e.y then return end
        local col,row=(e.x-22)//16,(e.y-76)//16
        if col<0 or col>=16 or row<0 or row>=16 then return end
        if mode~=5 then switch(5) end
        local i=row*16+col+1
        paint[i]=not paint[i]
    end)
    switch(1)
    ui:button(292,291,166,40,"亮度 50%",function(b)
        level=level%4+1
        b:set_text("亮度 "..(25*level).."%")
    end)
    ui:lights(function() return 0xFF7820 end)
    local function move(pos,v,a)
        v=(v+a)*0.92
        pos=pos+v
        if pos<1 or pos>14 then v=-0.7*v end
        return math.max(1,math.min(pos,14)),v
    end
    local function sample()
        if imu then
            local a=imu:read().accel
            local g=math.sqrt(1.0*a.x*a.x+1.0*a.y*a.y+1.0*a.z*a.z)/16384
            if mode==2 then
                x,vx=move(x,vx,-a.x/32768)
                y,vy=move(y,vy,a.y/32768)
            elseif g>1.7 then lit=true end
        end
        if meter then
            local pcm=input:read(bytes,0)
            local s=pcm and #pcm>0 and meter:push(pcm)
            if s and s.rms>0.18 then lit=false end
        end
    end
    local function intensity(col,row,t)
        if mode==1 then
            local r=math.sqrt((col-7.5)^2+(row-7.5)^2)
            return 125+120*math.sin(r-t/165)
        elseif mode==2 then
            return math.max(0,255-70*((col-x)^2+(row-y)^2))
        elseif mode==3 then
            if row>=9 and col>=5 and col<=10 then return 64 end
            local dx=col-7.5-math.sin(t/150)*(9-row)/9
            return lit and math.max(0,255-54*dx*dx-14*(row-5)^2) or 0
        end
        if mode==5 then return paint[row*16+col+1] and 255 or 0 end
        local u=(col+t//110)%24
        local glyph=letters[1+u//6]
        local bits=glyph and glyph[row-3] or 0
        return (bits & (16 >> (u%6)))~=0 and 255 or 0
    end
    return function(now)
        if not pcall(sample) then release(); ui:notice("传感器读取失败，请重新选择模式",true) end
        ctx.fillStyle=C.tile
        ctx:fillRect(0,0,256,256)
        for i=1,256 do
            local col,row=(i-1)%16,(i-1)//16
            local n=math.floor(intensity(col,row,now)*level/4)
            frame[i]=n
            shades[n]=shades[n] or string.format("#%02X%02X%02X",n,n,n)
            ctx.fillStyle=shades[n]
            ctx:fillRect(col*16+1,row*16+1,14,14)
        end
        show()
        ui:write("pixels",frame)
    end
end
return Lab.run("edu_light_2","创意点阵",setup,65)
