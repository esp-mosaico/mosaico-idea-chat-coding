local modules = require("mosaico_modules")
local led = require("led_strip")
local Panel = {}
Panel.__index = Panel

local FFT_FRAMES, MUSIC_BANDS = 256, 8
-- Map normalized PCM and Hann-corrected dBFS to the display's original level scales.
local PCM_FULL_SCALE = 32768
local SPECTRUM_FLOOR_DB, SPECTRUM_RANGE_DB = -78, 70
local pins = {left=48, right=47}
-- Caps on one channel and the sum of all 192 channel values, before user dimming.
local CHANNEL_LIMIT, FRAME_BUDGET = 48, 2048
local BMI270_COUNTS_PER_G = 16384  -- board configuration uses the +/-2 g range

local function close(handle)
    if handle then pcall(handle.close,handle) end
end

function Panel.new(confirmed)
    return setmetatable({confirmed=confirmed, status="preview", retry=0, scan=0}, Panel)
end

function Panel:release(clear)
    if self.strip and clear then pcall(self.strip.clear,self.strip) end
    close(self.strip)
    self.strip,self.slot,self.generation=nil,nil,nil
end

function Panel:stopSensor()
    close(self.analyzer)
    close(self.meter)
    close(self.input)
    close(self.imu)
    self.analyzer,self.meter,self.input,self.imu=nil,nil,nil,nil
    self.sensorError=nil
end

function Panel:__close()
    self:release(true)
    self:stopSensor()
end

function Panel:detect()
    local slots=modules.list()
    local candidate,unknown
    for _,s in ipairs(slots or {}) do
        if s.presence=="present" and s.owner=="free" and pins[s.slot] then
            if s.descriptor and s.descriptor.type=="matrix_led" then
                candidate=s
            elseif s.descriptor_state=="invalid" and not s.descriptor then
                if self.confirmed==s.slot then
                    candidate=candidate or s
                elseif not unknown then unknown=s.slot end
            end
        end
    end
    if self.strip and (not candidate or self.slot~=candidate.slot or self.generation~=candidate.generation) then
        if self.confirmed==self.slot then
            self.confirmed=nil
            candidate=nil
        end
        self:release(false)
    end
    self.unknown=unknown
    if not candidate then
        self.confirmed=nil
        self.status=unknown and "confirm" or "preview"
        return
    end
    if self.strip or self.retry>0 then return end
    local ok,strip=pcall(led.new,pins[candidate.slot],64)
    if not ok then
        self.status,self.retry="busy",2000
        return
    end
    self.strip,self.slot,self.generation=strip,candidate.slot,candidate.generation
    self.status=self.slot
end

function Panel:poll(dt)
    self.scan=self.scan-dt
    self.retry=math.max(0,self.retry-dt)
    if self.scan>0 then return end
    self.scan=250
    self:detect()
end

function Panel.index(i,slot,turn,mirror)
    local x,y=(i-1)%8,(i-1)//8
    if mirror then x=7-x end
    for _=1,turn do x,y=7-y,x end
    -- On the right, LED 0 is bottom-left and each column runs upward.
    -- Mounting the same board on the left rotates it by 180 degrees.
    local n=x*8+7-y
    return slot=="left" and 63-n or n
end

local function send(self,state)
    local sum=0
    for _,c in ipairs(state.pixels) do sum=sum+(c>>16)+((c>>8)&255)+(c&255) end
    -- Use the undimmed peak to keep breathing smooth under the global cap.
    if state.preset=="breathe" then
        local c=state.color
        sum=64*((c>>16)+((c>>8)&255)+(c&255))
    end
    local k=math.min(CHANNEL_LIMIT/255,FRAME_BUDGET/math.max(1,sum))*state.brightness/100
    for i,c in ipairs(state.pixels) do
        local idx=Panel.index(i,self.slot,state.turn,state.mirror)
        self.strip:set_pixel(idx,math.floor((c>>16)*k),math.floor(((c>>8)&255)*k),math.floor((c&255)*k))
    end
    self.strip:refresh()
end

function Panel:show(state)
    if self.strip and not pcall(send,self,state) then
        self:release(true)
        self.status,self.retry="busy",2000
    end
end

local function axis(a,key)
    return a[key:sub(2)]*(key:sub(1,1)=="-" and -1 or 1)
end

local function readSensor(self,mode)
    if mode=="music" then
        if not self.analyzer then
            local audio=require("audio")
            self.input=assert(audio.open_input())
            local format=self.input:info()
            self.pcmBytes=FFT_FRAMES*format.bytes_per_frame
            format.fft_size,format.window_size,format.bands=FFT_FRAMES,FFT_FRAMES,MUSIC_BANDS
            self.meter=assert(audio.meter(format))
            self.analyzer=assert(audio.spectrum(format))
        end
        local pcm=assert(self.input:read(self.pcmBytes,0))
        if #pcm==0 then return nil end
        local level,levelErr=self.meter:push(pcm)
        local spectrum,spectrumErr=self.analyzer:push(pcm)
        if level==nil or spectrum==nil then error(levelErr or spectrumErr) end
        if not level or not spectrum then return nil end
        spectrum.rms=level.rms*PCM_FULL_SCALE
        for i,db in ipairs(spectrum.bands) do
            spectrum.bands[i]=(db-SPECTRUM_FLOOR_DB)*255/SPECTRUM_RANGE_DB
        end
        return spectrum
    end
    if not self.imu then
        local orientation=require("board_manager").get_orientation()
        self.axes=orientation and orientation.imu or {x="+x",y="+y"}
        self.imu=require("imu").new({device="imu_sensor"})
    end
    local a=self.imu:read().accel
    local length=math.sqrt(1.0*a.x*a.x+1.0*a.y*a.y+1.0*a.z*a.z)
    if length<1 then return nil end
    -- At rest the accelerometer reports the reaction opposite gravity.
    return {x=-axis(a,self.axes.x)/length, y=axis(a,self.axes.y)/length, shake=length>1.7*BMI270_COUNTS_PER_G}
end

function Panel:sample(mode,dt)
    if self.mode~=mode then
        self:stopSensor()
        self.mode,self.sensorRetry=mode,0
    end
    if mode~="music" and mode~="sand" then return end
    self.sensorRetry=self.sensorRetry-dt
    if self.sensorRetry>0 then return end
    local ok,value=pcall(readSensor,self,mode)
    if ok then return value end
    self:stopSensor()
    self.sensorError=mode=="music" and "mic" or "imu"
    self.sensorRetry=1500
end

return Panel
