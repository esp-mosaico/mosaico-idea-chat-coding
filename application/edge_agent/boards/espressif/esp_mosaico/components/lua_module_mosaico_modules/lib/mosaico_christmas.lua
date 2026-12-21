-- Shared Christmas artwork for the 480 x 480 education Apps.
local lv=require("lvgl")
local display=require("display")
local Art={}
local P={
    bg="#092D38",pine="#093B3B",tile="#10404A",soft="#145551",edge="#347770",
    white="#FFFEF3",cream="#FFF5D9",muted="#BDE6DD",blue="#ABDFF7",
    mint="#7DE9BE",amber="#FFDA81",ink="#082C34",berry="#BB2D43",red="#C2263D",
    error="#FFADA5",teal="#126559"
}
Art.colors=P
local bulbs={"#FFB348","#FF6561","#54DAB1",P.amber}

-- LVGL copies each panel. Release the temporary pixels before drawing the next
-- one, and keep decoration out of hit testing and the hardware polling loop.
local function panel(ui,x,y,w,h,paint)
    -- The native allocation counts against the VM limit but cannot trigger GC.
    collectgarbage("collect")
    local canvas <close> = display.OffscreenCanvas(w,h,{format="rgb565"})
    local g=canvas:getContext("2d")
    g.lineCap="round"
    g.fillStyle=P.bg
    g:fillRect(0,0,w,h)
    local image=lv.image(ui.screen,{x=x,y=y,w=w,h=h,flags={clickable=false}})
    paint(g)
    assert(image:set_pixels(canvas))
end

local function tools(g)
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
        poly(P.amber,x,y-r,x+1,y-1,x+r,y,x+1,y+1,x,y+r,x-1,y+1,x-r,y,x-1,y-1)
    end
    return dot,box,poly,line,sparkle
end

local function sky(g,w,h,top,bottom)
    local tint=g:createLinearGradient(0,0,0,h)
    tint:addColorStop(0,top)
    tint:addColorStop(1,bottom)
    g.fillStyle=tint
    g:fillRect(0,0,w,h)
end

local function sprigs(g)
    local dot,_,poly=tools(g)
    -- Holly sprigs on either side of the title.
    for _,d in ipairs({-1,1}) do
        local x=240+87*d
        poly("#4EC49B",x,40,x+3*d,31,x+7*d,32,x+14*d,24,x+14*d,35,x+18*d,37,x+8*d,42)
        poly("#22976F",x,41,x+15*d,40,x+14*d,44,x+21*d,49,x+10*d,49,x+6*d,53)
        dot(P.berry,x+4*d,45,4)
        dot("#FF5C55",x,39,4)
        dot(P.cream,x-1,38,1)
    end
end

local function garland(g)
    local dot=tools(g)
    for i=0,3 do
        local x=i*120
        g.strokeStyle,g.lineWidth="#0A282E",2
        g:beginPath()
        g:moveTo(x,0)
        g:quadraticCurveTo(x+60,14,x+120,0)
        g:stroke()
        for j=0,4 do
            local t=(j+0.5)/5
            local a,b=x+120*t,2+28*t*(1-t)
            local c=bulbs[(i+j)%4+1]
            g.globalAlpha=0.13
            dot(c,a,b,6)
            g.globalAlpha=1
            dot(c,a,b,2.6)
        end
    end
end

function Art.frame(ui,hub)
    panel(ui,0,0,480,72,function(g)
        sky(g,480,72,P.pine,P.bg)
        garland(g)
        sprigs(g)
        if not hub then
            local dot=tools(g)
            dot(P.teal,376,40,6)
            dot(P.mint,376,40,3)
        end
    end)
    panel(ui,0,428,480,52,function(g)
        local dot,_,poly,line,sparkle=tools(g)
        line(P.edge,1,0,1,480,1)
        for _,d in ipairs({-1,1}) do
            local x=d==1 and 0 or 480
            for i=0,2 do
                local a=x+d*i*6
                poly(P.teal,a,52,a+d*4,25+i*6,a+d*10,52)
                poly("#248168",a,52,a+d*18,42+i*2,a+d*12,52)
            end
            dot(P.berry,x+d*15,44,4)
            dot("#FF6661",x+d*22,47,4)
            sparkle(x+d*15,15,5)
        end
    end)
end

local function snow(g)
    local dot,_,_,_,sparkle=tools(g)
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
end

local function village(g)
    local dot,box,poly,line=tools(g)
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
    box(P.white,203,261,14,5,2)
    box("#88423B",195,280,87,30,2)
    poly("#B24340",187,285,207,266,257,266,285,285)
    line(P.white,6,188,284,207,265)
    line(P.white,6,207,265,257,265)
    line(P.muted,4,189,285,234,285)
    poly("#AB5543",230,310,230,282,257,262,283,282,283,310)
    line(P.white,6,226,285,257,260)
    line(P.white,6,257,260,287,285)
    dot(P.amber,257,278,4)
    box("#512D39",250,288,14,22,3)
    for _,x in ipairs({200,215,234,269}) do
        box(P.amber,x,290,9,11,1)
        line("#B7643C",1,x+4,290,x+4,301)
        line("#B7643C",1,x,295,x+9,295)
    end
    drift("#D8F1E9",329,380,277,307)
    drift(P.white,308,204,293,348)
    drift("#E2F4EE",338,348,308,321)
end

local function tree(g)
    local dot,box,poly,line,sparkle=tools(g)
    -- Snow-laden boughs, baubles and a gold star.
    box("#9C5042",59,275,14,36)
    for j=0,3 do
        local y,w=294-j*23,61-j*11
        local function branch(c,b)
            poly(c,66,y-55,66-w,b-8,66-w*0.64,b-10,66-w*0.73,b-3,56,b-5,66,b,
                79,b-6,66+w*0.72,b-3,66+w*0.65,b-10,66+w,b-8)
        end
        branch("#B8DFDA",y+5)
        branch(P.white,y+2)
        branch(j%2==0 and "#0C6854" or "#108360",y-3)
        for i=-1,1 do
            local x,b=66+w*i*0.47,y-15-i*i*5
            local c=bulbs[(i+j)%3+1]
            dot(c,x,b,4)
            dot(P.white,x-1,b-1,1.3)
        end
    end
    poly(P.amber,66,156,76,187,50,168,82,168,56,187)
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
    parcel(25,298,29,19,P.amber,P.berry)
    parcel(68,285,34,33,P.berry,P.amber)
    parcel(55,304,23,16,"#2A9E84",P.cream)
end

local function snowman(g)
    local dot,box,poly,line=tools(g)
    -- A snowman in a berry-red stocking cap.
    line("#6B4140",4,382,282,356,256)
    line("#6B4140",4,360,260,351,261)
    line("#6B4140",4,432,280,458,267)
    line("#6B4140",4,451,271,453,262)
    dot("#BCE2EA",407,281,37)
    dot(P.white,403,277,34)
    dot("#BCE2EA",405,226,31)
    dot(P.white,402,224,29)
    box(P.berry,376,250,57,11,6)
    box("#E74645",383,253,12,33,4)
    box(P.amber,383,275,12,4,1)
    for _,x in ipairs({390,410}) do dot(P.bg,x,224,3) end
    for _,x in ipairs({383,419}) do dot("#FFB5A3",x,234,4) end
    poly("#FF8A39",399,227,399,235,381,231)
    for i=-2,2 do dot(P.bg,401+4*i,242-i*i,1.5) end
    for i=0,2 do dot(P.bg,409,271+i*13,3) end
    poly(P.berry,374,206,395,175,418,171,446,197,425,191,434,208)
    dot("#DE3444",404,192,20)
    line(P.white,12,375,206,433,209)
    dot(P.white,445,197,10)
end

-- The hub uses a shorter scene so that both slots stay in view.
function Art.hub(ui)
    panel(ui,0,72,480,126,function(g)
        sky(g,480,126,P.bg,"#538BA2")
        g:save()
        g:translate(0,-147)
        g:scale(1,0.82)
        snow(g)
        village(g)
        g:restore()
        g:save()
        g:translate(24,-97)
        g:scale(0.65)
        tree(g)
        g:restore()
        g:translate(151,-97)
        g:scale(0.65)
        snowman(g)
    end)
end

function Art.piano(ui)
    local lights={}
    panel(ui,0,72,480,84,function(g)
        local dot,box,_,line=tools(g)
        sky(g,480,84,P.bg,"#10394B")
        g:translate(0,-72)
        box("#062832",20,72,440,54,26)
        -- The large bulbs sit directly above their matching keys.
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
                line(P.bg,3,a,b,a,b+6)
                g.globalAlpha=0.16
                dot(c,a,b+7,9)
                g.globalAlpha=1
                dot(c,a,b+7,j%2==1 and 5 or 3)
                dot(P.white,a-1,b+6,1)
                if j%2==1 then
                    local lamp=ui:box(a-4,math.floor(b+3),8,8,P.white,4)
                    lamp:set_style({shadow_width=15,shadow_spread=4,shadow_color=P.amber,shadow_opa=232})
                    lamp:set_flag("hidden",true)
                    lights[#lights+1]=lamp
                end
            end
        end
        dot(P.amber,456,133,3)
    end)
    panel(ui,0,156,480,184,function(g)
        sky(g,480,184,"#10394B","#70B6C5")
        g:translate(0,-156)
        snow(g)
        village(g)
        tree(g)
        snowman(g)
    end)
    return lights
end

local function bow(g,x,y)
    local dot,_,poly,line=tools(g)
    for _,d in ipairs({-1,1}) do
        poly("#AD233D",x,y,x+d*12,y-2,x+d*22,y+21,x+d*13,y+16,x+d*7,y+22)
        dot("#DC3D45",x+d*13,y-3,10)
        poly("#DC3D45",x,y-5,x+d*15,y-12,x+d*14,y+6,x,y+4)
        line("#932339",3,x+d*4,y,x+d*14,y-4)
    end
    dot(P.amber,x,y,6)
    dot(P.cream,x-2,y-2,2)
end

-- The hardware ring sits on the wreath. Its LED circles remain live LVGL widgets.
function Art.wreath(ui)
    panel(ui,104,74,272,286,function(g)
        local dot,_,poly,line,sparkle=tools(g)
        dot("#071F2B",136,137,127)
        dot("#105148",136,137,125)
        dot("#092B35",136,137,88)
        dot("#307766",136,137,83)
        dot(P.tile,136,137,81)
        for i=1,36 do
            g:save()
            g:translate(136,137)
            g:rotate(i*math.pi/18)
            for _,d in ipairs({1,-1}) do
                local c=(i+d)%3==0 and "#3AA87A" or "#1B825B"
                poly(c,-8,-107,6,-108+14*d,22,-107+25*d,14,-108+8*d)
                line("#0A5E49",1,-5,-107,15,-107+d*18)
            end
            if i%3==1 then
                dot("#DB3C47",0,-104,5)
                dot(P.berry,6,-108,4)
                dot(P.white,-1,-106,1.4)
            elseif i%3==2 then
                sparkle(1,-112,5)
            end
            g:restore()
        end
        sparkle(83,138,6)
        sparkle(189,138,6)
        bow(g,136,70)
    end)
end

-- Snowy edges keep the middle of the instrument free for the live readings.
function Art.forest(ui,y,h)
    panel(ui,0,y,480,h,function(g)
        local dot,_,poly,_,sparkle=tools(g)
        sky(g,480,h,P.bg,"#17516A")
        for _,d in ipairs({-1,1}) do
            local x=d==1 and 0 or 480
            for i=1,8 do dot(P.muted,x+(i*21%83)*d,(i*31)%h,1) end
            for i=1,3 do
                local a=x+(6+24*(i-1))*d
                local b=math.min(70,h-8)*(i==2 and 1 or 0.65)
                for j=0,2 do
                    local k=h-j*b*0.23
                    local w=(0.32-j*0.065)*b
                    poly(i==2 and P.teal or "#378488",a-w,k,a,k-b/2,a+w,k)
                    poly(P.muted,a-w,k,a,k-b/2,a+w,k,a,k-b*0.36)
                end
                if i==2 then sparkle(a,h-b,6) end
            end
            poly(P.white,x,h-11,x+100*d,h,x,h)
        end
    end)
end

function Art.parcel(ui,x,y)
    panel(ui,x,y,76,68,function(g)
        local _,box,_,_,sparkle=tools(g)
        box(P.berry,14,25,48,39,5)
        box("#EA464B",10,21,56,13,4)
        box(P.amber,33,21,10,43)
        sparkle(6,14,5)
        sparkle(68,45,5)
        bow(g,38,16)
    end)
end

function Art.weather(ui)
    panel(ui,22,80,436,109,function(g)
        local dot,box,poly,line,sparkle=tools(g)
        for i=0,2 do
            local x=i*148
            box(P.edge,x,0,140,109,17)
            box(P.tile,x+1,1,138,107,16)
            for j=0,4 do
                dot(P.muted,x+15+27*j,6+j%2,1.5)
            end
            sparkle(x+117,44,4)
        end
        line(P.cream,10,39,23,39,44)
        dot(P.cream,39,44,8)
        dot("#FF6B60",39,44,5)
        line("#FF6B60",4,39,31,39,44)
        poly(P.blue,178,37,187,20,196,37)
        dot(P.blue,187,39,10)
        line(P.white,2,182,40,184,44)
        dot(P.amber,335,35,9)
        for i=1,8 do
            local a=i*math.pi/4
            local c,s=math.cos(a),math.sin(a)
            line(P.amber,3,335+13*c,35+13*s,335+16*c,35+16*s)
        end
    end)
end

function Art.card(ui)
    panel(ui,22,135,436,181,function(g)
        local dot,box,_,line,sparkle=tools(g)
        box(P.amber,0,14,436,167,19)
        box(P.tile,2,16,432,163,17)
        box(P.berry,2,39,432,10)
        bow(g,218,38)
        for i=1,6 do
            sparkle(i*22,28+i%2*31,4)
            sparkle(436-i*22,28+i%2*31,4)
        end
    end)
end

-- Leave an uncluttered gap for a centred reading.
function Art.trim(ui,y)
    panel(ui,0,y,480,26,function(g)
        local dot,box,_,line,sparkle=tools(g)
        for _,d in ipairs({-1,1}) do
            local x=d==1 and 24 or 456
            line(P.edge,1,x,2,x+d*88,2)
            for i,color in ipairs({P.berry,P.amber,P.teal}) do
                local a=x+d*(i*21-12)
                local b=i==2 and 18 or 13
                line(P.amber,1,a,2,a,b-5)
                box(P.amber,a-2,b-7,4,4,1)
                dot(color,a,b,5)
                dot(P.white,a-1,b-1,1)
            end
            sparkle(x+75*d,9,4)
        end
    end)
end

return Art
