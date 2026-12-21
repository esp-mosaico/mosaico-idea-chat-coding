local Lab=require("mosaico_lab")
local C=Lab.colors
local function setup(ui)
    local cells,paint,frame={},{},{}
    local color,level,mode,dirty=0xFF6040,2,1,true
    local selectMode
    for i=1,16 do
        paint[i]=0
        cells[i]=ui:button(22+(i-1)%4*56,128+(i-1)//4*52,50,47,"",function()
            selectMode(1)
            mode,dirty=1,true
            paint[i]=paint[i]==color and 0 or color
        end)
        cells[i]:set_style({radius=9})
    end
    selectMode=ui:choices(76,{"画笔","彩虹","水波"},function(i) mode,dirty=i,true end)
    local palette={}
    local function choose(c)
        color=c
        for rgb,b in pairs(palette) do
            b:set_style({outline_width=rgb==c and 2 or 0,outline_color=C.cream,outline_pad=1})
        end
        ui:notice(string.format("画笔 #%06X   再点同色方格可擦除",c))
    end
    for i,c in ipairs({0xFF6040,0xFFCA24,0x28E8A0,0x48ACFF,0xB679FF,0xFFFFFF}) do
        local x,y=258+(i-1)%3*69,128+(i-1)//3*52
        ui:box(x+24,y,13,8,C.amber,2)
        local b=ui:button(x+10,y+5,41,41,"",function() choose(c) end,string.format("#%06X",c))
        b:set_style({radius=21})
        b:set_ext_click_area(5)
        palette[c]=b
    end
    choose(color)
    ui:button(258,232,199,46,"亮度 50%",function(b)
        level=level%4+1
        dirty=true
        b:set_text("亮度 "..(level*25).."%")
    end)
    ui:button(258,284,199,46,"清空",function()
        mode,dirty=1,true
        selectMode(1)
        for i=1,16 do paint[i]=0 end
    end)
    ui:lights(function() return color end)
    local function scale(component) return (component & 255)*level//4 end
    return function(now)
        if mode==1 and not dirty then return end
        for i=1,16 do
            local x,y=(i-1)%4-1.5,(i-1)//4-1.5
            local c=paint[i]
            if mode==2 then c=Lab.wheel(now//12+(x+y)*28)
            elseif mode==3 then c=Lab.wheel(now//9-math.floor(65*math.sqrt(x*x+y*y))) end
            frame[i]=scale(c>>16)*65536+scale(c>>8)*256+scale(c)
            cells[i]:set_style({bg_color=c==0 and C.tile or string.format("#%06X",frame[i])})
        end
        dirty=not ui:write("pixels",frame)
    end
end
return Lab.run("edu_light_1","RGB 画板",setup,65)
