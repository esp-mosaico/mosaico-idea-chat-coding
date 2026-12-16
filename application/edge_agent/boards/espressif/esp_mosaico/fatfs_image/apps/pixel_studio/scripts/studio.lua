-- Frame coordinates start at the top left. All colors are RGB888.
local Studio = {}
Studio.__index = Studio
Studio.modes = {"draw", "effects", "faces", "lamp", "music", "sand"}
Studio.presets = {
    draw = {"canvas"},
    effects = {"rainbow", "breathe", "chase", "fire", "stars", "wave"},
    faces = {"heart", "smile", "wink", "cry", "love"},
    lamp = {"solid", "sunset", "ocean", "forest"},
    music = {"spectrum", "pulse", "trail"},
    sand = {"gold", "candy", "water"},
}
Studio.palette = {0xff325c, 0xff8429, 0xffdc43, 0x47f494, 0x24deff, 0x4285ff, 0xb97aff, 0xff64cb, 0xffffff, 0}
local function scale(c, k)
    local function channel(n) return math.floor(((c >> n) & 255) * k + 0.5) end
    return (channel(16) << 16) | (channel(8) << 8) | channel(0)
end
local function blend(a, b, k)
    local function channel(n)
        return math.floor(((a >> n)&255)*(1-k)+((b >> n)&255)*k+.5)
    end
    return (channel(16)<<16)|(channel(8)<<8)|channel(0)
end
local wheel = {0xff2244,0xffb000,0x66ff30,0x00ffed,0x2760ff,0xd027ff}
local function rainbow(h)
    local i = math.floor(h)
    return blend(wheel[i%6+1], wheel[(i+1)%6+1], h-i)
end
local function find(list, value)
    for i,v in ipairs(list) do if v == value then return i end end
end
local function blank()
    local pixels = {}
    for i=1,64 do pixels[i]=0 end
    return pixels
end

function Studio.new()
    local self = setmetatable({
        mode="faces", preset="heart", color=0xff325c, brightness=20, speed=100,
        canvas=blank(), pixels=blank(), grains=blank(), history={}, bars={},
        elapsed=0, turn=0, mirror=false, gravityTurn=0, page="home", dirty=true,
    }, Studio)
    self:resetSand()
    return self
end

function Studio:resetSand()
    for i=1,64 do self.grains[i] = i<=24 and i or 0 end
end

function Studio:checkpoint()
    if #self.history >= 12 then table.remove(self.history,1) end
    self.history[#self.history+1] = {table.unpack(self.canvas)}
end

function Studio:paint(x,y,first)
    if first then
        self:checkpoint()
        self.lastX,self.lastY=x,y
    end
    local a,b = self.lastX or x, self.lastY or y
    local n = math.max(1,math.abs(x-a),math.abs(y-b))
    for j=1,n do
        local u,v = math.floor(a+(x-a)*j/n+.5), math.floor(b+(y-b)*j/n+.5)
        self.canvas[v*8+u+1] = self.color
    end
    self.lastX,self.lastY = x,y
end

function Studio:edit(op)
    if op=="undo" then
        self.canvas=table.remove(self.history) or self.canvas
    elseif op=="clear" or op=="fill" then
        self:checkpoint()
        for i=1,64 do self.canvas[i] = op=="fill" and self.color or 0 end
    end
end

function Studio:artwork(slot, save)
    local storage=require("storage")
    local path=storage.join_path(storage.get_root_dir(),"pixel_studio_"..slot..".rgb")
    local function write()
        local f <close> = assert(io.open(path..".tmp","wb"))
        for _,c in ipairs(self.canvas) do assert(f:write(string.pack(">I3",c))) end
        assert(f:close())
        assert(os.rename(path..".tmp",path))
    end
    if save then return pcall(write) end
    local f <close> = io.open(path,"rb")
    if not f then return false end
    local data=f:read(193)
    if not data or #data~=192 then return false end
    self:checkpoint()
    for i=1,64 do self.canvas[i]=string.unpack(">I3",data,3*i-2) end
    return true
end

-- Validate the whole request before touching a live scene.
function Studio:control(p)
    local mode=p.mode or ((p.x or p.y or p.edit) and "draw") or self.mode
    local choices=self.presets[mode]
    if not choices then return false,"unknown mode" end
    local preset=p.preset or (mode==self.mode and self.preset or choices[1])
    if not find(choices,preset) then return false,"invalid preset for "..mode end
    if mode=="lamp" and p.color and not p.preset then preset="solid" end
    local color=self.color
    if mode~=self.mode and mode~="draw" and color==0 then color=self.palette[1] end
    if p.color~=nil then
        if type(p.color)~="string" or not p.color:match("^#?%x%x%x%x%x%x$") then return false,"use RRGGBB" end
        color=tonumber(p.color:sub(-6),16)
    end
    for field,limits in pairs({brightness={0,100},speed={25,200},x={1,8},y={1,8}}) do
        local v=p[field]
        if v~=nil and (type(v)~="number" or not math.tointeger(v) or v<limits[1] or v>limits[2]) then
            return false,"invalid "..field
        end
    end
    if p.x or p.y or p.edit then
        if mode~="draw" or ((p.x==nil)~=(p.y==nil)) or (p.edit and (p.x or not find({"clear","fill","undo"},p.edit))) then
            return false,"draw requires x and y, or clear/fill/undo"
        end
    end
    if mode~=self.mode or preset~=self.preset then
        self.elapsed=0
        self.bars={}
        if mode=="sand" then self:resetSand() end
    end
    self.mode,self.preset,self.color=mode,preset,color
    self.speed=math.tointeger(p.speed or self.speed)
    self.brightness=math.tointeger(p.brightness or self.brightness)
    if p.x then self:paint(p.x-1,p.y-1,true) end
    if p.edit then self:edit(p.edit) end
    self.page,self.dirty="scene",true
    return true
end

function Studio:next(delta)
    local list=self.presets[self.mode]
    return self:control({preset=list[(find(list,self.preset)-1+delta)%#list+1]})
end

local heart={0x66,0xff,0xff,0xff,0x7e,0x3c,0x18,0}
local small={0,0x24,0x7e,0x7e,0x3c,0x18,0,0}
local function face(name,x,y,t)
    if name=="heart" then
        local beat=t%1.25
        local mask=(beat<.23 or (beat>.32 and beat<.51)) and heart or small
        return mask[y+1] & (128 >> x) ~= 0 and 0xff204e or 0
    end
    local u=math.min(x,7-x)
    if name=="love" and ((y==1 and (u==0 or u==2)) or (y==2 and u<=2) or (y==3 and u==1)) then
        return 0xff2870
    end
    local wink=name=="wink" and x>=4 and t%1.6<.9
    local eye=wink and y==2 and u<=2 or not wink and u==2 and (y==2 or y==1 and t%2.6<2.35)
    if name~="love" and eye then return 0xffdc49 end
    if name=="cry" and u==1 and y==3+math.floor(t*6)%5 then return 0x30aeff end
    local row=name=="cry" and 6 or 5
    return ((u==1 and y==row) or (u>=2 and y==11-row)) and 0xffbc39 or 0
end

local gradients={sunset={0x962cfc,0xff6a18},ocean={0x1439ed,0x21ffd8},forest={0x008563,0xc3ff42}}
local function effect(name,x,y,t,c)
    if name=="rainbow" then return rainbow((x+y)*.38+t*1.5) end
    if name=="breathe" then return scale(c,.53+.47*math.sin(t*2.7)) end
    if name=="chase" then
        local d=(t*24-y*8-(y%2==0 and x or 7-x))%64
        return scale(c, math.max(0,1-d/14))
    end
    if name=="stars" then
        local v=math.max(0,math.sin(t*(1.2+x*.1)+x*17+y*23+x*y))
        return scale(0x9bcaff,v^12)
    end
    if name=="fire" then
        local v=math.min(1,math.max(0,(y-1+math.sin(x+t*6)+math.sin(x*7-y+t*9)*1.3)/6))
        return v<.5 and scale(0xff2700,v*2) or blend(0xff2700,0xffde36,v*2-1)
    end
    return scale(0x20ecff, math.max(0,1-math.abs(y-3.5-2.6*math.sin(x*.8+t*3))*.48))
end

-- Sweep from the downhill edge so each grain moves at most once per tick.
function Studio:fall(dx,dy)
    for _=1,self.gravityTurn do dx,dy=-dy,dx end
    local major=math.max(math.abs(dx),math.abs(dy))
    if major<.12 then return end
    local ax,ay=0,0
    if math.abs(dx)>math.abs(dy) then ax=dx>0 and 1 or -1 else ay=dy>0 and 1 or -1 end
    local side=(dx*ay+dy*ax)/major
    local grains=self.grains
    for j=7,0,-1 do
        for k=0,7 do
            local x=ax==0 and k or (ax>0 and j or 7-j)
            local y=ay==0 and k or (ay>0 and j or 7-j)
            local i=1+y*8+x
            if grains[i]~=0 then
                local function move(s)
                    local xx,yy=x+ax+s*ay,y+ay+s*ax
                    if xx<0 or xx>7 or yy<0 or yy>7 then return false end
                    local dest=yy*8+xx+1
                    if grains[dest]~=0 then return false end
                    grains[dest],grains[i]=grains[i],0
                    return true
                end
                local s=side>0 and 1 or -1
                if math.abs(side)<.1 then s=math.random(0,1)*2-1 end
                if not (math.random()<math.abs(side) and move(s)) and not move(0) and not move(s) and math.abs(side)<.5 then
                    move(-s)
                end
            end
        end
    end
end

function Studio:render(dt,sample)
    self.elapsed=(self.elapsed+dt*self.speed/100)%600000
    local t=self.elapsed/1000
    local name,mode=self.preset,self.mode
    if mode=="sand" and sample then
        if sample.shake then self:resetSand() end
        self:fall(sample.x,sample.y)
    elseif mode=="music" and sample then
        for i=8,1,-1 do
            local v=math.max(0,math.min(8,(sample.bands[i]-95)/15))
            if name=="trail" and i>1 then self.bars[i]=self.bars[i-1] or 0
            else self.bars[i]=math.max(name=="spectrum" and v or math.min(8,sample.rms/400), (self.bars[i] or 0)-.65) end
        end
    end
    for i=1,64 do
        local x,y=(i-1)%8,(i-1)//8
        local c=0
        if mode=="draw" then c=self.canvas[i]
        elseif mode=="faces" then c=face(name,x,y,t)
        elseif mode=="effects" then c=effect(name,x,y,t,self.color)
        elseif mode=="lamp" then
            local g=gradients[name]
            c=g and blend(g[1],g[2],(x+y)/14) or self.color
        elseif mode=="sand" and self.grains[i]~=0 then
            local id=self.grains[i]
            c=name=="candy" and rainbow(id*.7) or scale(name=="gold" and 0xffb32c or 0x18ccff,.55+.15*(id%4))
        elseif mode=="music" and sample then
            local height=self.bars[x+1]
            if name=="pulse" then
                if math.sqrt((x-3.5)^2+(y-3.5)^2)<height*.7 then c=rainbow(t+y*.3) end
            elseif height>7.5-y then c=rainbow(2.9-(7-y)*.42) end
        end
        self.pixels[i]=c
    end
end
return Studio
