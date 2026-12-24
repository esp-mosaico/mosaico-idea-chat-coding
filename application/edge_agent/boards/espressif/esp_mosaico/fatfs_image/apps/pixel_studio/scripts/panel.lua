local modules = require("mosaico_modules")
local led = require("led_strip")
local Panel = {}
Panel.__index = Panel

local FFT_FRAMES, MUSIC_BANDS = 256, 8
local MUSIC_BUFFER_MS = 100
-- Map normalized PCM and Hann-corrected dBFS to the display's original level scales.
local PCM_FULL_SCALE = 32768
local SPECTRUM_FLOOR_DB, SPECTRUM_RANGE_DB = -78, 70
local SCAN_MS, STRIP_RETRY_MS = 250, 2000
local SENSOR_RETRY_MS = 1500
local MATRIX_TYPE = "matrix_led"
-- Caps on one channel and the sum of all 192 channel values, before user dimming.
local CHANNEL_LIMIT, FRAME_BUDGET = 48, 2048
local BMI270_COUNTS_PER_G = 16384  -- board configuration uses the +/-2 g range

local function close(handle)
    if handle then pcall(handle.close,handle) end
end

function Panel.new(confirmed)
    local self=setmetatable({status="checking", retry=0, scan=0}, Panel)
    self:poll(0)
    if self.unknown and self.unknown.slot==confirmed then self:confirm() end
    return self
end

function Panel:release(clear)
    if self.strip and clear then pcall(self.strip.clear,self.strip) end
    close(self.strip)
    close(self.lease)
    self.lease=nil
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

local function attach(self,candidate)
    self.unknown=nil
    local manual=candidate.descriptor_state=="invalid"
    local options=manual and {allow_invalid_descriptor=true} or {type=MATRIX_TYPE}
    local lease=modules.claim(candidate.slot,options)
    if not lease then
        self.status="busy"
        return
    end
    -- Claiming advances the generation once. Reject a swap since detection or confirmation.
    local info=lease:info()
    if not info or info.slot~=candidate.slot or info.owner~="claimed" or info.presence~="present" or
       info.generation~=candidate.generation+1 or not info.pins or not info.pins.h4 then
        close(lease)
        self.status="checking"
        return
    end
    local ok,strip=pcall(led.new,info.pins.h4,64)
    if not ok or not strip then
        close(lease)
        self.status,self.retry="busy",STRIP_RETRY_MS
        return
    end
    self.lease,self.strip,self.slot,self.generation=lease,strip,info.slot,info.generation
    self.status=self.slot
end

function Panel:confirm()
    if self.unknown then attach(self,self.unknown) end
end

function Panel:detect()
    if self.lease then
        local info=self.lease:info()
        if info and info.generation==self.generation and info.owner=="claimed" and info.presence=="present" then return end
        self:release(false)
    end
    local slots=modules.list()
    local candidate,unknown,busy,checking
    for _,s in ipairs(slots or {}) do
        if s.presence=="present" then
            if s.descriptor and s.descriptor.type==MATRIX_TYPE then
                if s.owner=="free" then candidate=s else busy=true end
            elseif s.descriptor_state=="invalid" and not s.descriptor and s.owner=="free" then
                unknown=unknown or s
            elseif s.descriptor_state=="unknown" then checking=true end
        elseif s.presence=="unknown" then checking=true end
    end
    self.unknown=nil
    if candidate and self.retry==0 then
        attach(self,candidate)
    elseif busy or candidate then
        self.status="busy"
    elseif unknown then
        self.unknown,self.status=unknown,"confirm"
    else
        self.status=(not slots or checking) and "checking" or "missing"
    end
end

function Panel:rescan()
    if self.lease then return end
    local ok=modules.rescan()
    self.status,self.scan,self.retry="checking",ok and SCAN_MS or 0,0
end

function Panel:poll(dt,force)
    self.scan=self.scan-dt
    self.retry=math.max(0,self.retry-dt)
    if self.scan>0 and not force then return end
    self.scan=SCAN_MS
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
        self.status,self.retry="busy",STRIP_RETRY_MS
        return false
    end
    return true
end

local function axis(a,key)
    return a[key:sub(2)]*(key:sub(1,1)=="-" and -1 or 1)
end

local function readMusic(self)
    if not self.analyzer then
        local audio=require("audio")
        self.input=assert(audio.open_input({buffer_ms=MUSIC_BUFFER_MS}))
        local format=self.input:info()
        self.pcmBytes=FFT_FRAMES*format.bytes_per_frame
        self.remaining=self.pcmBytes
        self.readLimit=math.ceil(format.sample_rate*format.buffer_ms/1000/FFT_FRAMES)+1
        format.fft_size,format.window_size,format.bands=FFT_FRAMES,FFT_FRAMES,MUSIC_BANDS
        self.meter=assert(audio.meter(format))
        self.analyzer=assert(audio.spectrum(format))
    end
    -- A display tick spans several FFT windows. Drain at most one ring and keep short peaks.
    local peak
    for _=1,self.readLimit do
        local pcm=assert(self.input:read(self.remaining,0))
        if #pcm==0 then break end
        self.remaining=self.remaining-#pcm
        if self.remaining==0 then self.remaining=self.pcmBytes end
        local level,levelErr=self.meter:push(pcm)
        local spectrum,spectrumErr=self.analyzer:push(pcm)
        if level==nil or spectrum==nil then error(levelErr or spectrumErr) end
        if level and spectrum then
            spectrum.rms=level.rms*PCM_FULL_SCALE
            if peak then
                peak.rms=math.max(peak.rms,spectrum.rms)
                for i,db in ipairs(spectrum.bands) do peak.bands[i]=math.max(peak.bands[i],db) end
            else peak=spectrum end
        end
    end
    if peak then
        for i,db in ipairs(peak.bands) do
            peak.bands[i]=(db-SPECTRUM_FLOOR_DB)*255/SPECTRUM_RANGE_DB
        end
    end
    return peak
end

local function readSensor(self,mode)
    if mode=="music" then return readMusic(self) end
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
    if ok then
        if value then self.sensorError=nil end
        return value
    end
    if not self.sensorError then print("pixel_studio",mode,tostring(value)) end
    self:stopSensor()
    self.sensorError=mode=="music" and "mic" or "imu"
    self.sensorRetry=SENSOR_RETRY_MS
end

return Panel
