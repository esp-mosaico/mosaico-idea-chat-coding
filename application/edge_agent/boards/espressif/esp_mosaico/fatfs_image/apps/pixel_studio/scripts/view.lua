local Winter=require("winter")
local View={}
View.__index=View
local bg,card,muted,white=Winter.night,Winter.pine,Winter.frost,Winter.cream
local mint,gold=Winter.mint,Winter.gold
local LIGHT_INTERVAL_MS=650
local names={draw="像素画板",effects="炫彩灯效",faces="动态表情",lamp="氛围灯",music="音乐律动",sand="重力沙漏"}
local labels={
    rainbow="彩虹",breathe="呼吸",chase="流水",fire="火焰",stars="星空",wave="海浪",
    heart="心跳",smile="微笑",wink="眨眼",cry="流泪",love="喜欢",
    solid="纯色",sunset="日落",ocean="海洋",forest="森林",
    spectrum="频谱",pulse="脉冲",trail="声波",gold="金沙",candy="彩砂",water="蓝沙",
}
local status={missing="仅预览", checking="检测中", left="左灯板", right="右灯板", busy="灯板忙",confirm="选择灯板"}
local prompt={missing="未检测到灯板", checking="正在检测灯板", busy="灯板暂不可用", confirm="请确认灯板型号"}
local X,Y,CELL=28,72,36
local function inside(x,y,l,t,w,h)
    return x>=l and x<l+w and y>=t and y<t+h
end
local function rect(ctx,x,y,w,h,r,c)
    ctx.fillStyle=0xff000000 | c
    ctx:fillRoundRect(x,y,w,h,r)
end
local function text(ctx,x,y,label,sz,c)
    ctx.fillStyle=0xff000000 | (c or white)
    ctx.font=sz.."px Studio"
    ctx.textAlign="center"
    ctx.textBaseline="middle"
    ctx:fillText(label,x,y)
end
function View.new(screen)
    return setmetatable({screen=screen,ctx=screen:getContext("2d"),buttons={},phase=0,lightMs=0}, View)
end
function View:button(x,y,w,h,label,action,fill,ink)
    local primary=action=="files" or action=="mix" or action=="next"
    local face=fill or (primary and Winter.berry or card)
    if type(action)=="number" then
        rect(self.ctx,x,y,w,h,12,face)
    else
        local line=face==card and 0x357063 or face==Winter.berry and 0xe16968 or face
        rect(self.ctx,x,y,w,h,14,line)
        rect(self.ctx,x+1,y+1,w-2,h-2,13,face)
    end
    if label~="" then text(self.ctx,x+w/2,y+h/2,label,20,ink) end
    self.buttons[#self.buttons+1]={x,y,w,h,action}
end

function View:header(s,p)
    local ctx=self.ctx
    if s.page=="connect" then
        self:button(30,16,82,44,"退出","quit")
        text(ctx,240,38,"像素工坊",26,gold)
        return
    end
    local home=s.page=="home"
    self:button(30,16,82,44,home and "退出" or "返回",home and "quit" or "back")
    local title=home and "像素工坊" or s.page=="settings" and "灯板设置" or s.page=="mix" and "调色板" or s.page=="files" and "画板存档" or names[s.mode]
    text(ctx,180,38,title,26,gold)
    self:button(249,16,74,44,self.listening and "结束" or "小智","voice",self.listening and gold or Winter.berry,self.listening and bg or white)
    Winter.hat(ctx,246,23)
    self:button(332,16,116,44,status[p.status],"settings",card,p.strip and mint or gold)
end

function View:connect(p)
    local ctx=self.ctx
    Winter.sprite(ctx,"effects",195,94,6)
    text(ctx,240,219,prompt[p.status],26,gold)
    if p.unknown then
        local side=p.unknown.slot=="right" and "右侧" or "左侧"
        text(ctx,240,264,"请核对"..side.."模块是否为 8 x 8 彩灯板",20,muted)
        self:button(94,304,292,56,"确认使用"..side.."灯板","confirm",gold,bg)
    else
        text(ctx,240,269,p.status=="busy" and "灯板可用后将自动连接" or "请在左侧或右侧插入 8 x 8 彩灯板",21,muted)
        self:button(94,304,292,56,"重新检测","rescan",gold,bg)
    end
    self:button(94,374,292,56,"仅在屏幕预览","preview")
end

function View:home(s)
    local ctx=self.ctx
    Winter.lights(ctx,self.phase)
    for i,mode in ipairs(s.modes) do
        local x,y=23+((i-1)%2)*222,99+((i-1)//2)*106
        local w,h=212,93
        self.buttons[#self.buttons+1]={x,y,w,h,mode}
        Winter.tile(ctx,mode,x,y,w,h)
        text(ctx,x+141,y+47,names[mode],23)
    end
end

function View:settings(s,p)
    local ctx=self.ctx
    text(ctx,240,98,"灯板方向",22,muted)
    self:button(36,126,196,58,"旋转 "..s.turn*90 .."度","rotate")
    self:button(246,126,196,58,s.mirror and "镜像 开" or "镜像 关","mirror")
    text(ctx,240,230,"自动识别左右插槽",21,mint)
    if p.unknown and not p.strip then
        local side=p.unknown.slot=="right" and "右侧" or "左侧"
        text(ctx,240,278,side.."模块型号未知",22)
        text(ctx,240,319,"请确认装的是 8 x 8 彩灯板",19,muted)
        self:button(90,365,300,60,"确认使用"..side.."灯板","confirm",gold,bg)
    else
        text(ctx,240,292,p.strip and "已连接，拔出后停止输出" or "未连接时可在屏幕预览",20,muted)
        self:button(90,360,300,60,"完成","back",gold,bg)
    end
end

function View:controls(s,p)
    local ctx=self.ctx
    if s.mode=="draw" then
        for i,op in ipairs({"undo","clear","fill","files"}) do
            self:button(332,74+(i-1)*73,120,62,({"撤销","清空","填充","存档"})[i],op)
        end
    else
        text(ctx,392,102,labels[s.preset],25,gold)
        self:button(332,140,120,54,"上一种","prev")
        self:button(332,204,120,54,"下一种","next")
        if s.mode=="sand" then self:button(332,287,120,58,"重置","reset")
        elseif s.mode=="music" then text(ctx,392,312,p.sensorError and "重试中" or "麦克风",21,muted)
        elseif s.mode=="lamp" then self:button(332,287,120,58,"调色","mix")
        else self:button(332,287,120,58,s.speed.."% 速度","speed") end
    end
    if s.mode=="draw" or s.mode=="lamp" or s.mode=="effects" and (s.preset=="breathe" or s.preset=="chase") then
        for i,c in ipairs(s.palette) do
            local x=22+(i-1)*40
            if c==s.color then rect(ctx,x-2,371,39,39,13,white) end
            self:button(x,373,35,35,c==0 and (s.mode=="draw" and "擦" or "黑") or "",i,c,white)
        end
        self:button(422,373,35,35,"调","mix")
    elseif s.mode=="sand" then
        text(ctx,141,390,p.sensorError and "传感器重试中" or "倾斜设备让沙子流动",20,muted)
        self:button(266,368,184,44,"方向 "..s.gravityTurn*90 .."度","gravity")
    else
        text(ctx,240,390,p.sensorError and "无法采集声音，正在重试" or s.mode=="music" and "随环境声音变化" or "点击画面切换效果",20,muted)
    end
end

local channels={0xff4460,0x47f494,0x4285ff}
function View:mixer(s)
    local ctx=self.ctx
    rect(ctx,42,82,396,72,18,s.color)
    rect(ctx,172,99,136,38,12,bg)
    text(ctx,240,118,string.format("#%06X",s.color),22)
    for i,color in ipairs(channels) do
        local value=(s.color >> (8*(3-i))) & 255
        local y=200+(i-1)*69
        text(ctx,58,y,({"红","绿","蓝"})[i],22,color)
        rect(ctx,101,y-5,255,10,5,card)
        if value>0 then rect(ctx,101,y-5,value,10,5,color) end
        rect(ctx,89+value,y-12,24,24,12,white)
        text(ctx,410,y,value,22)
    end
    self:button(90,390,300,58,"完成","back",gold,bg)
end

function View:draw(s,p,dt)
    local twinkle=false
    if s.page=="home" then
        self.lightMs=self.lightMs+dt
        if self.lightMs>=LIGHT_INTERVAL_MS then
            self.lightMs=self.lightMs-LIGHT_INTERVAL_MS
            self.phase=(self.phase+1)%4
            twinkle=true
        end
    end
    local side=p.unknown and p.unknown.slot
    local full=s.dirty or self.status~=p.status or self.side~=side or self.error~=p.sensorError or self.notice
    if not full and not twinkle and (s.page~="scene" or s.mode=="lamp" or s.mode=="draw") then return end
    local ctx=self.ctx
    local _,redraw=self.screen:beginFrame(full and {clear=0xff000000 | bg} or nil)
    if full or redraw then
        if not full then rect(ctx,0,0,480,480,0,bg) end
        self.buttons={}
        Winter.trim(ctx,s.page=="home")
        self:header(s,p)
        if s.page=="connect" then self:connect(p)
        elseif s.page=="home" then self:home(s)
        elseif s.page=="settings" then self:settings(s,p)
        elseif s.page=="mix" then self:mixer(s)
        elseif s.page=="files" then
            for i=1,3 do
                local y=94+(i-1)*95
                text(ctx,92,y+32,"作品 "..i,23,muted)
                self:button(163,y,125,64,"保存","save"..i)
                self:button(301,y,125,64,"读取","load"..i)
            end
            text(ctx,240,411,"保存会覆盖对应位置的作品",19,muted)
        else self:controls(s,p) end
        if s.page=="home" or s.page=="scene" then
            text(ctx,65,442,"亮度",20,muted)
            rect(ctx,107,438,256,9,4,card)
            local w=math.floor(256*s.brightness/100)
            if w>0 then rect(ctx,107,438,w,9,4,gold) end
            Winter.knob(ctx,107+w,442)
            text(ctx,412,442,s.brightness.."%",20,gold)
        end
        self.status,self.side,self.error,s.dirty=p.status,side,p.sensorError,false
    elseif twinkle then
        Winter.lights(ctx,self.phase)
    end
    if s.page=="scene" then
        ctx.fillStyle=0xff000000 | bg
        ctx:fillRect(X,Y,CELL*8,CELL*8)
        for i,c in ipairs(s.pixels) do
            rect(ctx,X+((i-1)%8)*CELL+2,Y+((i-1)//8)*CELL+2,32,32,7,c==0 and 0x153338 or c)
        end
    end
    if self.notice then
        rect(ctx,128,207,224,66,16,Winter.berry)
        text(ctx,240,240,self.notice,23)
    end
    self.screen:endFrame()
end

function View:action(s,p,key)
    s.dirty=true
    if type(key)=="number" then
        s.color=s.palette[key]
        if s.mode=="lamp" then s.preset="solid" end
    elseif key=="quit" then self.quit=true
    elseif key=="voice" then
        local ok
        if self.chat then
            if self.listening then ok=self.chat:end_conversation() else ok=self.chat:start() end
        end
        if not ok then self.notice,self.remaining="小智不可用",1200 end
    elseif key=="back" then
        if s.page=="settings" then s.page=self.previous
        elseif s.page=="files" or s.page=="mix" then s.page="scene"
        else s.page="home" end
    elseif key=="settings" then
        if s.page~="settings" then self.previous,s.page=s.page,"settings" end
    elseif key=="confirm" then p:confirm()
    elseif key=="rescan" then p:rescan()
    elseif key=="preview" then s.page="home"
    elseif key=="rotate" then s.turn=(s.turn+1)%4
    elseif key=="mirror" then s.mirror=not s.mirror
    elseif key=="gravity" then s.gravityTurn=(s.gravityTurn+1)%4
    elseif key=="reset" then s:resetSand()
    elseif key=="files" then s.page="files"
    elseif key:match("^save%d") or key:match("^load%d") then
        local save=key:sub(1,4)=="save"
        local ok=s:artwork(key:sub(-1),save)
        self.notice=ok and (save and "已保存" or "已读取") or (save and "保存失败" or "暂无作品")
        self.remaining=900
        if ok then s.page="scene" end
    elseif key=="prev" or key=="next" then s:next(key=="prev" and -1 or 1)
    elseif key=="speed" then s.speed=s.speed>=200 and 50 or math.min(200,s.speed+50)
    elseif key=="mix" then
        s.page="mix"
        if s.mode=="lamp" then s.preset="solid" end
    elseif s.presets[key] then
        s:control({mode=key})
    else s:edit(key) end
end

function View:touch(s,p,e)
    local x,y=e.x,e.y
    if e.type=="up" then self.drag=nil return end
    if e.type~="down" and e.type~="move" then return end
    if e.type=="down" then
        self.drag=nil
        if s.page=="mix" and inside(x,y,80,166,300,207) then
            self.drag="mix"
            self.shift=8*(2-(y-166)//69)
        elseif (s.page=="scene" or s.page=="home") and inside(x,y,90,418,290,55) then
            self.drag="light"
        elseif s.page=="scene" and inside(x,y,X,Y,288,288) then
            if s.mode=="draw" then
                self.drag="paint"
            else self:action(s,p,"next") end
        else
            for _,b in ipairs(self.buttons) do
                if inside(x,y,b[1],b[2],b[3],b[4]) then self:action(s,p,b[5]) break end
            end
        end
    end
    if self.drag=="mix" then
        local value=math.max(0,math.min(255,math.floor(x-101)))
        s.color=(s.color & ~(255 << self.shift)) | (value << self.shift)
        s.dirty=true
    elseif self.drag=="light" then
        s.brightness=math.max(0,math.min(100,math.floor((x-107)*100/256+.5)))
        s.dirty=true
    elseif self.drag=="paint" and inside(x,y,X,Y,288,288) then
        s:paint((x-X)//CELL,(y-Y)//CELL,e.type=="down")
        s.dirty=true
    end
end
return View
