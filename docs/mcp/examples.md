# Task and source map

Check `device.probe` for registered modules first. For each module read the README, the selected example and the implementation under `src/` when behavior depends on lifetimes, buffer formats or cleanup. Native modules take precedence over package-local helpers.

| Task | Read and adapt |
| --- | --- |
| App layout and local helpers | [Starter](../../components/lua_modules/lua_module_app/examples/app_project_example.lua), [Pixel Studio](../../application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/pixel_studio/scripts/main.lua) and its sibling modules |
| Interactive UI | [LVGL](../../components/lua_modules/lua_module_lvgl/README.md) and [touch example](../../components/lua_modules/lua_module_lvgl/examples/lvgl_touch.lua) |
| Animated canvas | [Display](../../components/lua_modules/lua_module_display/README.md) and [frame loop](../../components/lua_modules/lua_module_display/examples/display_game_2d.lua) |
| Camera and images | [Capture](../../components/lua_modules/lua_module_camera/examples/camera_capture.lua), [transform and save](../../components/lua_modules/lua_module_image/examples/image_transform_save.lua) and [storage](../../components/lua_modules/lua_module_storage/README.md) |
| Audio | [Audio API](../../components/lua_modules/lua_module_audio/README.md), [tone](../../components/lua_modules/lua_module_audio/examples/audio_device_tone.lua) and [record/play](../../components/lua_modules/lua_module_audio/examples/audio_record_play_aac.lua) |
| Orientation and sensors | [Board axes](../../components/lua_modules/lua_module_board_manager/README.md), [IMU](../../components/lua_modules/lua_module_imu/README.md) and [magnetometer](../../components/lua_modules/lua_module_magnetometer/README.md) |
| Expansion App | [Education UI helpers](../../application/edge_agent/boards/espressif/esp_mosaico/components/lua_module_mosaico_modules/lib/mosaico_lab.md) and [motion example](../../application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/edu_motion/scripts/main.lua) |
| Background jobs, IPC and voice | [App guide](../../components/lua_modules/lua_module_app/README.md) and [manifest and command examples](../../components/lua_modules/lua_module_app/skills/app_creator/references/app-package-spec.md) |

Use one foreground display owner. Keep handlers short, yield between frames and reuse buffers. For a 480 × 480 RGB565 image budget 460800 bytes before copies, temporary transforms and JPEG encoding. Check both free bytes and the largest available block. Load package assets relative to `runtime.context().script_path` using `storage.join_path`. Store mutable data outside the installed tree.

A background App and its children cannot take the display. Define its commands in the manifest, explicitly allow intended voice operations, validate arguments, signal readiness after setup and reply on the requesting instance. See [runtime contexts and resource queries](../../components/lua_modules/lua_module_runtime/README.md).
