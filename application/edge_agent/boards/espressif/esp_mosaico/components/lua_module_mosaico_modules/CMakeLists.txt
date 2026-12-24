idf_component_register(
    SRCS "src/lua_module_mosaico_modules.c" "src/edu_catalog.c" "src/edu_device.c"
    INCLUDE_DIRS "src"
    REQUIRES
        claw_lua_runtime
        mosaico_module_mgr
    PRIV_REQUIRES
        esp-mosaico-bsp
        mosaico_module_key_array
        mosaico_module_rotary_knob
        mosaico_module_lighting_ctrl_1
        mosaico_module_lighting_ctrl_2
        mosaico_module_side_power
        mosaico_module_ir_env
        mosaico_module_motion_ctrl
        mosaico_module_drive_gen
        mosaico_module_touch_exp
        mosaico_module_dual_nfc
        esp_timer
)
