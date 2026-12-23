-- Board library shared by independent education packages. Each App gets its own Lua VM.
local lv = require("lvgl")
local time = require("time")
local app = require("app")
local modules = require("mosaico_modules")
local Lab = {}
Lab.__index = Lab
Lab.art = require("mosaico_christmas")
Lab.colors = Lab.art.colors
local C = Lab.colors

function Lab:label(x,y,w,caption,color,large)
    return lv.label(self.screen, {x=x,y=y,w=w,h=large and 40 or 29,text=caption,
        long_mode="dot", style={font=large and self.title or self.body,text_align="center",text_color=color or C.white}})
end

function Lab:box(x,y,w,h,color,r)
    return lv.container(self.screen,{x=x,y=y,w=w,h=h,flags={scrollable=false,clickable=false},
        style={pad=0,radius=r or 16,border_width=0,bg_opa=255,bg_color=color or C.tile}})
end

function Lab:button(x,y,w,h,caption,action,accent)
    local warning=accent==C.red
    local dark=not accent or warning or accent==C.berry
    local b = lv.button(self.screen,{x=x,y=y,w=w,h=h,text=caption,unstyled=true,style={
        main={radius=16,border_width=warning and 2 or (accent and 0 or 1),
              border_color=warning and C.amber or C.edge,bg_opa=255,bg_color=accent or C.soft,pad=0,
              text_color=dark and C.white or C.ink},pressed={opa=165}}})
    b:on("clicked",function()
        if not self.done then action(b) end
    end)
    return b
end

function Lab:select(buttons,n)
    for i,b in ipairs(buttons) do
        b:set_style({bg_color=i==n and C.berry or C.soft,text_color=i==n and C.white or C.muted,
            border_color=i==n and "#EE6973" or C.edge})
    end
end

function Lab:choices(y,items,fn,selected)
    local buttons = {}
    local stride = 444 // #items
    local function select(n)
        self:select(buttons,n)
    end
    for i,name in ipairs(items) do
        buttons[i]=self:button(22+(i-1)*stride,y,stride-8,46,name,function()
            if fn(i)~=false then select(i) end
        end)
    end
    select(selected or 1)
    return select
end

function Lab:notice(msg,bad)
    self.footer:set_text(msg)
    self.footer:set_style({text_color=bad and C.error or C.muted})
end

function Lab:write(...)
    local ok,err = self.dev:write(...)
    if not ok then
        if err.code=="detached" then self.done=true end
        self:notice(err.message,true)
    end
    return ok
end

function Lab:read(...)
    local data,err = self.dev:read(...)
    if not data then
        if err.code=="detached" then self.done=true end
        self:notice(err.message,true)
    end
    return data
end

function Lab:keep(handle)
    self.handles[#self.handles+1] = handle
    return handle
end

function Lab:__close()
    for i=#self.handles,1,-1 do
        local h=self.handles[i]
        pcall(h.close,h)
    end
    if self.dev then
        local ok,err=self.dev:close()
        if not ok then self.result.failed=true; print("education close",err.message) end
    end
    lv.deinit()
end

local function make_view(self,id,title,loading)
    -- The LVGL task can animate the root while Lua loads fonts and opens the board.
    lv.spinner(loading,{align="center",w=44,h=44,style={
        main={arc_width=5,arc_color=C.edge},indicator={arc_width=5,arc_color=C.amber}}})
    self.body=lv.font_load({size=19,cache_size=110})
    self.title=lv.font_load({size=26,cache_size=50})
    lv.set_default_font(self.body)
    lv.label(loading,{align="center",y=52,text=title,style={font=self.title,text_color=C.cream}})
    if id=="edu_touch" then
        lv.label(loading,{align="center",y=88,text="正在校准，请松开触摸键",style={text_color=C.muted}})
    end
    self.screen=lv.create_screen()
    self.screen:set_style({pad=0,bg_color=C.bg})
    self.screen:set_flag("scrollable",false)
    Lab.art.frame(self,id=="edu_hub")
    self:button(28,18,82,44,"返回",function() self.done=true end)
    self:label(114,22,252,title,C.cream,true)
    self.footer=self:label(24,436,432,"",C.muted)
end

local function find_slot(id,opt)
    local slots,err=modules.list()
    if not slots then return nil,err.message end
    local found
    for _,s in ipairs(slots) do
        if (not opt.slot or opt.slot==s.slot) and s.education_app==id and s.owner=="free" and
            (not opt.generation or s.generation==opt.generation) then
            if found then return nil,"两侧型号相同，请从子板实验室选择" end
            found=s
        end
    end
    return found,"请连接匹配的子板，或检查占用状态"
end

-- setup returns the tick function. A child can also be started without the hub.
function Lab.run(id,title,setup,period)
    local opt=type(args)=="table" and args or {}
    lv.init({bg_color=C.bg})
    local ui <close> = setmetatable({handles={},result={automatic=opt.automatic~=false}},Lab)
    local loading=lv.screen()
    make_view(ui,id,title,loading)
    local tick
    if id=="edu_hub" then
        tick=setup(ui,opt)
    else
        local s,msg=find_slot(id,opt)
        if s then
            local err
            ui.slot=s.slot
            ui.dev,err=modules.open_education(s.slot,id,s.generation)
            if err then msg=err.message end
        end
        if ui.dev then
            ui:label(368,27,82,ui.slot=="left" and "左槽" or "右槽",C.mint)
            tick=setup(ui,opt)
        else
            ui.result.failed=true
            ui:label(20,184,440,"未能打开子板",C.amber,true)
            ui:label(18,237,444,msg)
            if opt.generation then ui.done=true end
        end
    end
    ui.screen:load()
    loading:clean()
    assert(app.ready())
    local last,check
    while not ui.done do
        local now=time.millis()
        if ui.dev and (not check or time.elapsed_ms(check)>=100) then
            check=now
            if not ui.dev:connected() then break end
        end
        if tick and (not last or time.elapsed_ms(last)>=period) then
            last=now
            if ui.monitor then ui.monitor(now) end
            if not ui.done then tick(now) end
        end
        if not ui.done then lv.process_events(math.min(period,20),8) end
    end
    return ui.result
end

function Lab.wheel(h)
    local function channel(n)
        return math.floor(255*math.max(0,math.min(1,math.abs((h/60+n)%6-3)-1)))
    end
    return channel(0)*65536+channel(4)*256+channel(2)
end

function Lab:canvas(x,y,w,h)
    local canvas=self:keep(require("display").OffscreenCanvas(w,h,{format="rgb565"}))
    local image=lv.image(self.screen,{x=x,y=y,w=w,h=h})
    return canvas:getContext("2d"),function() image:set_pixels(canvas) end,image
end

-- External loads stay off until tapped. PWM buttons show the last accepted duty.
function Lab:lights(color)
    local on=false
    Lab.art.trim(self,334)
    local voltage=self:label(22,334,436,"",C.cream)
    local last
    self.monitor=function(now)
        if last and time.elapsed_ms(last)<1000 then return end
        last=now
        local data=self:read()
        if data then voltage:set_text(string.format("VBAT   %.2f V",data.mv/1000)) end
    end
    self:button(22,362,109,56,"灯带 关",function(b)
        if self:write("strip",on and 0 or color()) then
            on=not on
            b:set_text(on and "灯带 开" or "灯带 关")
            b:set_style({bg_color=on and C.amber or C.soft,text_color=on and C.ink or C.white})
        end
    end)
    for i=1,3 do
        local duty=0
        local prefix="P"..i.." "
        self:button(139+(i-1)*109,362,101,56,prefix.."0%",function(b)
            local nextDuty=(duty+25)%125
            if self:write("pwm",i-1,math.floor(nextDuty*255/100)) then
                duty=nextDuty
                b:set_text(prefix..duty.."%")
                b:set_style({bg_color=duty>0 and C.amber or C.soft,text_color=duty>0 and C.ink or C.white})
            end
        end)
    end
end

return Lab
