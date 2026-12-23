# Hardware and live state

Read [board specifications and bus routing](../../application/edge_agent/boards/espressif/esp_mosaico/README.md) for the detected hardware revision. The [board configuration](../../application/edge_agent/boards/espressif/esp_mosaico/board_devices.yaml) describes configured devices. The running firmware determines which APIs and resources are available.

| device.probe topic | Inspect before deciding |
| --- | --- |
| `modules` | Registered modules, max concurrent jobs, memory, time and result budgets |
| `system` | Chip, reset reason, uptime, memory pools and DATA space when available |
| `hardware` | Board metadata, onboard components, display geometry, orientation and already initialized camera paths |
| `display` | Exclusive owner and LVGL status. Check dimensions against `device.describe.board.display` before laying out the screen |
| `resources` | Shared or exclusive claims. Supply optional `resource` for one registry key. A free resource can be claimed immediately after the query |
| `expansion` | Left/right presence, generation, ownership, descriptor validity, type, variant, bus, mapped pins and example when available |

Missing modules may return `module_unavailable`. A missing camera path can mean uninitialized hardware. Probes neither claim slots nor trigger scans.

## Expansion workflow

Read [slot APIs](../../application/edge_agent/boards/espressif/esp_mosaico/components/lua_module_mosaico_modules/README.md) and [pin mappings and recipes](../../application/edge_agent/boards/espressif/esp_mosaico/components/lua_module_mosaico_modules/skills/mosaico_expansion/references/modules.md). Both `reference` and `slots[].example` resolve relative to `development.board_root`.

1. Check presence, descriptor state, type, board ID and owner. Ignore invalid descriptors. Resolve an education example only for a recognized slot.
2. For motion control the left slot supports four servo channels and the right two. Both support two motors. Key array LEDs require the left slot. Touch expansion supports the left slot. Lighting board IDs 1 and 2 use different drivers.
3. Claim the matching type and slot in the owning script. Verify the lease info again before I/O, including generation, bus and mapped pins. Treat a changed generation as a new connection. Stop outputs before release, handle removal and close leases deterministically.

Inspect [the firmware query](../../application/edge_agent/main/app_mcp_probe.lua) and [education mapping](../../application/edge_agent/boards/espressif/esp_mosaico/components/lua_module_mosaico_modules/src/edu_catalog.c) when adding a board type.
