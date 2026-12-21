local Lab=require("mosaico_lab")
local C=Lab.colors
local names={"1","2","3","A","4","5","6","B","7","8","9","C","*","0","#","D"}
local colors={0x3BE9BE,0x85B6FF,0xBF99FF,0xFFB45C}
local function setup(ui)
    local keys,labels,frame={},{},{}
    local width,tested,presses,previous,history
    local last=ui:label(18,78,444,"",C.mint)
    Lab.art.parcel(ui,367,111)
    local count=ui:label(351,204,108,"",C.amber,true)
    ui:label(356,176,98,"已测",C.muted)
    for i=1,16 do
        keys[i]=ui:box(0,0,74,66)
        labels[i]=ui:label(0,0,74,"",C.ink,true)
    end
    local function reset()
        tested,presses,previous,history=0,0,-1,""
        last:set_text("按下任意按键")
    end
    local function layout(n)
        width=n
        reset()
        local dx,dy=328//n,296//n
        for i=1,16 do
            keys[i]:set_flag("hidden",i>n*n)
            labels[i]:set_flag("hidden",i>n*n)
            if i<=n*n then
                local x,y=24+(i-1)%n*dx,119+(i-1)//n*dy
                keys[i]:set_pos(x,y)
                keys[i]:set_size(dx-8,dy-10)
                labels[i]:set_width(dx-8)
                labels[i]:set_pos(x,y+(dy-10)//2-18)
                labels[i]:set_text(n==4 and names[i] or tostring(i))
            end
        end
        if n==3 then ui:notice("直接扫描 3 x 3 矩阵，无背光")
        else ui:notice(ui.slot=="left" and "按键与背光同步" or "右槽保留串口，背光仅限左槽") end
    end
    layout(4)
    ui:button(358,256,96,60,"4 x 4",function(b)
        local n=7-width
        if ui:write("layout",n) then layout(n); b:set_text(n.." x "..n) end
    end)
    ui:button(358,333,96,62,"清空",reset)
    return function()
        local s=ui:read()
        if not s or previous==s.mask then return end
        previous=s.mask
        local n=0
        tested=tested | s.mask
        for i=1,width*width do
            local bit=1 << (i-1)
            local active,done=s.mask & bit~=0,tested & bit~=0
            if done then n=n+1 end
            if s.down & bit~=0 then
                presses=presses+1
                history=(history..(width==4 and names[i] or tostring(i))):sub(-12)
                last:set_text(string.format("%s     累计  %d 次",history,presses))
            end
            keys[i]:set_style({bg_color=active and C.berry or done and C.teal or C.cream,
                border_color=C.amber,border_width=active and 2 or 0,
                shadow_width=1,shadow_color=done and C.pine or "#CA9E69",shadow_offset_y=active and 0 or 3})
            labels[i]:set_style({text_color=done and C.white or C.pine})
            frame[i]=active and 0xFFFFFF or done and colors[1+(i-1)//4] or 0
        end
        count:set_text(n.."/"..(width*width))
        if width==4 and ui.slot=="left" then ui:write("pixels",frame) end
    end
end
return Lab.run("edu_keypad","彩色按键",setup,18)
