-- SPDX-License-Identifier: Apache-2.0
-- Embedded, fixed read-only queries. Never resolve a module from writable storage.
local function native(name)
    if package.preload[name] then return require(name) end
end

local unavailable = { state = "module_unavailable" }
if args.topic == "system" then
    local sys, storage = native("system"), native("storage")
    local info = sys and sys.info() or { state = "module_unavailable" }
    if info.chip then info.chip.mac = nil end
    info.memory = sys and sys.memory()
    info.storage = storage and storage.get_free_space()
    return info
elseif args.topic == "hardware" then
    local board = native("board_manager")
    if not board then return unavailable end
    local info = board.get_board_info()
    local result = { board = info, display = board.get_display_shape(),
                     orientation = board.get_orientation(), camera = board.get_camera_paths() }
    if info and info.name == "esp_mosaico" then
        result.onboard = { touch = "CST9217", audio = "ES8311", imu = "BMI270",
                           magnetometers = { "BMM150", "BMM150" }, battery = "BQ27220",
                           storage = "SPI NAND", slots = { "left", "right" } }
    end
    return result
elseif args.topic == "display" then
    local display, lvgl = native("display"), native("lvgl")
    local info = display and display.status() or { state = "module_unavailable" }
    info.lvgl = lvgl and lvgl.status()
    return info
elseif args.topic == "expansion" then
    local modules = native("mosaico_modules")
    if not modules then return unavailable end
    local slots, err = modules.snapshot()
    if not slots then return { state = "unavailable", reason = err and err.code } end
    for _, slot in ipairs(slots) do
        local d = slot.descriptor
        if d then
            slot.descriptor = { type = d.type, type_id = d.type_id, board_id = d.board_id }
            local left = slot.slot == "left"
            if d.type == "motion_ctrl" then
                slot.capabilities = { motors = 2, servos = left and 4 or 2 }
            elseif d.type == "key_array" then
                slot.capabilities = { leds = left }
            elseif d.type == "touch_exp" then
                slot.capabilities = { supported_slot = left }
            elseif d.type == "lighting_ctrl" then
                slot.capabilities = { supported_variant = d.board_id == 1 or d.board_id == 2 }
            end
            if slot.education_app then slot.example = "fatfs_image/apps/" .. slot.education_app end
        end
    end
    return { slots = slots, reference = "components/lua_module_mosaico_modules/skills/mosaico_expansion/references/modules.md" }
end
return unavailable
