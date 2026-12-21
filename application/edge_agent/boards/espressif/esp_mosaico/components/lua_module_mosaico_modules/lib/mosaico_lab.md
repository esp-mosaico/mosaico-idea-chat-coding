# Mosaico education App helpers

`local Lab = require("mosaico_lab")` loads the shared UI for the 480 × 480 Mosaico screen. `Lab.art` exposes the Christmas artwork from `mosaico_christmas`. Its palette is also available as `Lab.colors`.

* `Lab.run(id, title, setup, period_ms)` owns the foreground LVGL session, claims the matching education board and calls `setup(ui, args)` once. Return a function accepting the current millisecond counter for periodic updates. The hub uses the same loop without claiming hardware. Optional launch arguments are `slot`, `generation`, `automatic` and, for the hub, `resume` and `failed`.
* `ui:read(...)` and `ui:write(...)` forward to the education device. Failure displays an error. Loss of the slot ends the session. `ui.slot` identifies the selected side. `ui:keep(handle)` closes an additional resource when leaving.
* `ui:label(x,y,w,text,color?,large?)`, `ui:box(x,y,w,h,color?,radius?)` and `ui:button(x,y,w,h,text,action,accent?)` return LVGL widgets. The action receives its button. `ui:choices(y,names,action,initial?)` returns a selection updater. The action receives a one-based index and can return false to reject a change. Use `ui:select(buttons, n)` to highlight the one-based selection in a custom button group.
* `ui:notice(message,is_error?)` sets the footer. `ui:canvas(x,y,w,h)` returns a 2D drawing context and an upload function. `ui:lights(color_fn)` adds strip and PWM buttons. `Lab.colors` contains the UI palette. `Lab.wheel(degrees)` returns a packed RGB integer.
* Set `ui.done=true` to exit with `ui.result`. The hub returns a slot and generation to request a handoff. The board host independently validates the slot. Apps have no direct permission to change the desktop foreground.
