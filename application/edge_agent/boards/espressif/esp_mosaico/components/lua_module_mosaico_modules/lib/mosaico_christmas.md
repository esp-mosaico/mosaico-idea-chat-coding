# Mosaico Christmas artwork

`local art = require("mosaico_christmas")` loads the artwork for the 480 × 480 education Apps. The same table is available as `Lab.art` from `require("mosaico_lab")`. Draw each scene once in the setup callback, before adding its controls. Decorative panels ignore touch input.

* `art.colors` provides the shared palette as HTML color strings. `Lab.run` calls `art.frame(ui, is_hub)` for the header and footer automatically.
* `art.hub(ui)` draws the winter village above the two slots. `art.piano(ui)` draws the Touch Lab scene and returns eight hidden light widgets in key order. Call `lights[i]:set_flag("hidden", not pressed)` to follow a key.
* `art.wreath(ui)`, `art.weather(ui)` and `art.card(ui)` draw the backgrounds for the knob ring, sensor readings and NFC card respectively.
* `art.forest(ui, y, h)` draws a full-width winter landscape of height `h`. `art.trim(ui, y)` adds a 26-pixel-high row of ornaments with space for a centered reading. `art.parcel(ui, x, y)` draws a 76 × 68 gift at the supplied top-left corner. All positions are screen pixels.
