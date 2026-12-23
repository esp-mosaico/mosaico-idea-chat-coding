# Diagnosis and recovery

| Symptom | Next check |
| --- | --- |
| Connection refused | Confirm the device address, port 18791, Web Console service switch and network reachability. Keep the endpoint on a trusted LAN. |
| Cloud guide missing or source mismatch | Use the direct board and App links in `device.describe`. Check the target's module list, API versions and actual build checkout. Record any uncertain assumptions. |
| Unknown tool | Re-read `tools/list`. Older firmware can advertise `lua.modules`, `lua.probe`, `app.begin` and separate Lua/App job tools. Check available actions before using incremental staging. |
| Lost start or install response | Check session jobs or the installed revision before retrying. An HTTP disconnect can occur after acceptance. |
| Display busy or capture unavailable | Query display and job status, wait for a completed frame and retry between frames. Only a running display owner from the same session can be captured. Check PSRAM and LVGL snapshot support. |
| Read-only, stale or changed package | Compare installed and staged revisions, reconcile changes and start a fresh project. Keep the original expected revision through install. Stop only owned work. |
| Upload conflict or incomplete file | Inspect the staged file list and byte lengths. Restart the affected file at offset zero or discard the project. A failed upload leaves the installed App untouched. |
| Out of memory or repeated reset | Inspect `system`, `modules` and `resources`. Reduce live images, log volume, file chunks or concurrent workers. Collect the reset reason, job error and last log cursor. |

For protocol details read the [MCP component](../../components/lua_modules/lua_module_mcp_server/README.md). For failed updates inspect [workspace handling](../../components/lua_modules/lua_module_mcp_server/src/mcp_server_app_workspace.c) and [registry transactions](../../components/runtime/app_registry/src/app_registry.c). Keep a known-good source tree for a separately validated reinstall.
