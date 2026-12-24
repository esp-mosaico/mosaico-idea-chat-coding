-- Pixel ornaments use the same fixed grid as the Launcher artwork.
local Winter = {
    night=0x071f21, pine=0x15443e, berry=0xae3043,
    cream=0xfff6de, gold=0xffd07a, frost=0xbddbd1, mint=0x8de7b2,
}
local colors = {
    W=0xfff9ea, I=0xa5dbed, B=0x5484a4, K=0x30243b,
    R=0xfc394b, D=0xb11a39, P=0xff9390, S=0xffc08b,
    Y=0xffc441, L=0xffed90, O=0xd7782c, T=0x845033,
    G=0x239963, M=0x65e6a1, F=0x12644c, C=0x56e4fa,
}
local sprites = {
    draw={ -- peppermint pencil
        "..........RR...",
        ".........RPPD..",
        "........RPRRRD.",
        ".......WIRRRDD.",
        "......GWIRRDD..",
        ".....MMGWIID...",
        "....WWMGGIB....",
        "...RRWWGGF.....",
        "..PRRRWIF......",
        ".WWPRRDD.......",
        ".YSWPRD........",
        ".YSSII....M....",
        ".OKTT...MMGYY..",
        "KKK....GGYRRD..",
        ".......F..RD...",
    },
    effects={
        ".......Y.......",
        ".....YLLLY.....",
        "......YYY......",
        ".....YMGMY.....",
        "......MGM......",
        ".....MGYGF.....",
        "....MWMGGRF....",
        "...WWIIWWWWW...",
        ".....MGRGF.....",
        "....MYGGGMC....",
        "...MMGGYGGGF...",
        "..MRGGGGGYYGF..",
        ".WWWWIIWWWWIIW.",
        "......OTO......",
        "......TTT......",
    },
    faces={
        "......RRRRR....",
        ".....RPRRRRR...",
        "....RPRRRDDRR..",
        "...RPRRRRRD.WW.",
        "..RRRRRRRDD.WI.",
        ".WWWWWWWWWWW...",
        ".WIWWWWWWIWW...",
        "..WSSSSSSSW....",
        ".WWKSSSSKSWI...",
        ".WPPSRRSPPWI...",
        ".IWWWSSWWWWI...",
        "..WWWWKWWWI....",
        "...IWWWWWI.....",
        "....IWWWI......",
        "......WI.......",
    },
    lamp={
        "......YY.......",
        ".....Y..O......",
        ".....Y..O......",
        "....RRRRRD.....",
        "...RPRRRRDD....",
        "..RRRRRRRDDD...",
        "..YOOOOOOOOY...",
        "...RLLYYLLD....",
        "...RLYRWYLD....",
        "...RYYWWYYD....",
        "...RLOYYOLD....",
        "...RLLLLLLD....",
        "..RPRRRRRRDD...",
        ".RRRRRRRRDDDD..",
        ".....MMRRGGG...",
    },
    music={
        "...MM....GG....",
        "...GMM..GGG....",
        "....GMRRRG.....",
        ".....RPRD...YY.",
        "....LLYYYO..Y..",
        "...LYWYYYYO.Y..",
        "..LYWYYYYOOYY..",
        "..LYWYYYYOO....",
        "..LYYYYYYOO....",
        "..LYYYYYYOO....",
        ".LYYYYYYYOOO...",
        "LYLLLLLLLLLYO..",
        "OOOOOOOOOOOOO..",
        ".....YYO.......",
        "......O........",
    },
    sand={
        "..YYYYYYYYYYY..",
        "..LOOOOOOOOOT..",
        "...I.......B...",
        "...IWWWWWWWB...",
        "...IICCCCIBB...",
        "....IWCICBB....",
        ".....IWCB......",
        "......ICI......",
        ".....I.C.B.....",
        "....I..W..B....",
        "...I...C...B...",
        "...I..WWI..B...",
        "...IWWIICCCB...",
        "..LYYYYYYYYYO..",
        "..OOOOOOOOOOT..",
    },
}
-- Combine adjacent pixels of one color into runs for the LCD.
function Winter.sprite(ctx,name,x,y,size)
    for row,line in ipairs(sprites[name]) do
        local i=1
        while i<=#line do
            local key=line:sub(i,i)
            local j=i+1
            while line:sub(j,j)==key do j=j+1 end
            if colors[key] then
                ctx.fillStyle=0xff000000 | colors[key]
                ctx:fillRect(x+(i-1)*size,y+(row-1)*size,(j-i)*size,size)
            end
            i=j
        end
    end
end

local function dot(ctx,x,y,r,c)
    ctx.fillStyle=0xff000000 | c
    ctx:fillCircle(x,y,r)
end

local function sparkle(ctx,x,y,r,c)
    ctx.fillStyle=0xff000000 | c
    ctx:fillRect(x-1,y-r,2,r*2)
    ctx:fillRect(x-r,y-1,r*2,2)
    ctx:fillRect(x-2,y-2,4,4)
end

function Winter.hat(ctx,x,y)
    ctx.fillStyle=0xfff3404b
    ctx:fillPolygon({x,y,x+2,y-14,x+10,y-19,x+23,y-14,x+12,y-13,x+20,y-5})
    ctx.fillStyle=0xffc51a32
    ctx:fillPolygon({x+6,y-9,x+12,y-13,x+20,y-5,x+7,y-3})
    ctx.fillStyle=0xfffdf8ed
    ctx:fillPolygon({x-4,y,x+21,y-8,x+23,y-2,x-2,y+6})
    dot(ctx,x+23,y-14,4,colors.W)
    dot(ctx,x-3,y+3,3,colors.W)
    dot(ctx,x+22,y-5,3,colors.W)
end

local bulbs={0xff636a,0xffdb75,0x79f1c2,0xffac50,0x87deff}
local function cordY(x)
    local t=(x%240)/120-1
    return 64+12*(1-t*t)
end

-- All the moving lights fit in one narrow band above the menu.
function Winter.lights(ctx,phase)
    ctx.fillStyle=0xff000000 | Winter.night
    ctx:fillRect(0,62,480,30)
    ctx.strokeStyle=0xff997844
    ctx.lineWidth=2
    for x=0,460,20 do ctx:line(x,cordY(x),x+20,cordY(x+20)) end
    for i=0,15 do
        local x=15+i*30
        local y=math.floor(cordY(x))
        local c=bulbs[i%#bulbs+1]
        local bright=(i+phase)%4==0
        ctx.fillStyle=(bright and 0x46000000 or 0x19000000) | c
        ctx:fillCircle(x,y+6,bright and 9 or 7)
        ctx.fillStyle=0xffceaa68
        ctx:fillRect(x-2,y-1,4,6)
        dot(ctx,x,y+7,4,c)
        dot(ctx,x-1,y+6,bright and 2 or 1,Winter.cream)
    end
    -- Holly at the center hook.
    ctx.fillStyle=0xff38b477
    ctx:fillPolygon({238,73,225,63,215,65,221,74,234,77})
    ctx:fillPolygon({242,73,255,63,265,65,259,74,246,77})
    dot(ctx,235,72,5,colors.R)
    dot(ctx,245,72,5,colors.D)
    dot(ctx,240,79,5,colors.R)
    dot(ctx,234,70,1.5,colors.W)
end

function Winter.tile(ctx,mode,x,y,w,h)
    local green=mode=="draw" or mode=="lamp" or mode=="music"
    local edge=green and 0x438975 or 0xc35554
    local fill=green and 0x105046 or 0x872435
    ctx.fillStyle=0xff000000 | edge
    ctx:fillRoundRect(x,y,w,h,19)
    ctx.fillStyle=0xff000000 | fill
    ctx:fillRoundRect(x+2,y+2,w-4,h-4,17)
    Winter.sprite(ctx,mode,x+15,y+(h-60)//2,4)
    sparkle(ctx,x+17,y+17,4,Winter.gold)
    sparkle(ctx,x+w-19,y+h-18,4,green and 0x71bd9d or 0xe77472)
    dot(ctx,x+w-28,y+h-12,1.5,Winter.cream)
    dot(ctx,x+73,y+15,1.5,Winter.cream)
    local start=x+w-66
    local drip=green and 30 or 10
    ctx.fillStyle=0xffd5ede7
    ctx:fillRoundRect(start, y-1, 47, 6, 3)
    ctx:fillRoundRect(start+drip, y, 6, 10, 3)
    ctx.fillStyle=0xfffffff2
    ctx:fillRoundRect(start+3, y-2, 40, 6, 3)
    dot(ctx,start+drip,y-1,5,colors.W)
    dot(ctx,start+21,y-1,4,colors.W)
end

function Winter.trim(ctx,home)
    if not home then
        ctx.fillStyle=0xff766441
        ctx:fillRect(24,65,202,1)
        ctx:fillRect(254,65,202,1)
        sparkle(ctx,240,65,5,Winter.gold)
    end
    for i=1,8 do
        local x=i%2==0 and 10 or 470
        local y=85+i*39
        sparkle(ctx,x,y,3+i%3,0x72a79f)
        dot(ctx,x+(i%2==0 and 4 or -4),y+13,1.5,0xc5e2dd)
    end
    ctx.fillStyle=0xff6aa7a1
    ctx:fillPolygon({0,480,0,449,42,463,84,469,126,465,190,474,274,468,340,472,412,461,480,454,480,480})
    ctx.fillStyle=0xffe3f6ed
    ctx:fillPolygon({0,480,0,454,60,470,119,469,190,477,260,472,355,475,422,463,480,461,480,480})
end

function Winter.knob(ctx,x,y)
    dot(ctx,x,y,13,Winter.night)
    dot(ctx,x,y,11,Winter.gold)
    dot(ctx,x,y,8,colors.R)
    dot(ctx,x-3,y-3,2.5,Winter.cream)
end

return Winter
