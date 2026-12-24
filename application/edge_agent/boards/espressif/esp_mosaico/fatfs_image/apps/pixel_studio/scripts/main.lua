local app = require("app")
local display = require("display")
local time = require("time")
local Studio = require("studio")
local View = require("view")
local Panel = require("panel")

local screen <close> = assert(display.open())
local font <close> = assert(display.loadFont("Studio", "/system/fonts/NotoSansSC-Regular-sub.ttf"))
local panel <close> = Panel.new(args and args.confirmed_slot)
local state,view = Studio.new(),View.new(screen)
if not panel.strip then state.page="connect" end
local available,voice = pcall(require,"xiaozhi")
local chat <close> = available and voice.open_chat() or nil
view.chat=chat

local function disconnected()
    view.drag,state.page,state.dirty=nil,"connect",true
end

local function command(message)
    if message.command=="status" then return true end
    if message.command~="control" then return false,"unknown command" end
    if not panel.strip then return false,"panel_"..panel.status end
    local ok,reason=state:control(message.payload or {})
    if ok then view.drag=nil end
    return ok,reason
end

local function reply(id,ok,reason)
    local result={
        ok=ok and not panel.sensorError, error=reason or panel.sensorError,
        mode=state.mode, preset=state.preset, brightness=state.brightness,
        color=string.format("#%06X",state.color), speed=state.speed,
        panel=panel.status, connected=panel.strip~=nil, page=state.page,
    }
    local sent,err=app.reply(id,result)
    if not sent then print("pixel_studio reply",err.code) end
end

local last,voiceWait=time.millis(),0
local active={connecting=true,provisioning=true,listening=true,speaking=true}
local ready=false
while not view.quit do
    local start=time.millis()
    local dt=math.min(250,start-last)
    last=start
    voiceWait=voiceWait-dt
    if chat and voiceWait<=0 then
        local listening=active[chat:poll().state] or false
        if listening~=(view.listening or false) then state.dirty=true end
        view.listening,voiceWait=listening,350
    end
    if view.notice then
        view.remaining=view.remaining-dt
        if view.remaining<=0 then view.notice,state.dirty=nil,true end
    end
    for event in screen:events() do view:touch(state,panel,event) end
    if view.quit then break end
    local msg=app.receive_command()
    local old=panel.strip
    panel:poll(dt,msg~=nil)
    if old and not panel.strip then disconnected()
    elseif state.page=="connect" and panel.strip then state.page,state.dirty="home",true end
    local ok,reason
    if msg then ok,reason=command(msg) end
    local home=state.page=="home" or state.page=="connect" or (state.page=="settings" and view.previous=="home")
    local mode=home and "idle" or state.mode
    local sample=panel:sample(mode,dt)
    local moving=not home and mode~="draw" and mode~="lamp"
    if moving or state.dirty or old~=panel.strip then
        if home then
            for i=1,64 do state.pixels[i]=0 end
        else state:render(dt,sample) end
        if not panel:show(state) then
            disconnected()
            panel:sample("idle",0)
            if ok and msg.command=="control" then ok,reason=false,"panel_"..panel.status end
        end
    end
    if msg and msg.command_id then reply(msg.command_id,ok,reason) end
    view:draw(state,panel,dt)
    if not ready then assert(app.ready()) ready=true end
    local period=home and 75 or 50
    time.sleep_ms(math.max(1,period-time.elapsed_ms(start)))
end
return true
