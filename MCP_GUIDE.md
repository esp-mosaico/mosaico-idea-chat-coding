# ESP-Mosaico development over MCP

Use one Streamable HTTP session at `http://DEVICE_IP:18791/mcp` on a trusted LAN. The endpoint allows unauthenticated code execution. Keep the session open through validation, screenshots, logs and cleanup. Device MCP handles live queries, scripts, packages and jobs. The client reads the [source repository](https://github.com/esp-mosaico/mosaico-idea-chat-coding) directly.

## Identify the target

1. Call `device.describe({})`. Read `board`, `firmware_version`, `lua_version`, sizes and `development`. Keep the firmware's `source_commit` and `source_state` with the test report. The board metadata version and the physical hardware revision have different meanings.
2. Read `development.raw_url` or open `guide_url`. Resolve relative links at the same repository revision. For a source checkout, fetch `development.revision` from `development.repository`. Only use a trusted repository. Never forward MCP headers, credentials or device data to GitHub.
3. `pinned` identifies a configured cloud commit. A moving branch, missing commit, dirty build or unknown source leaves differences possible. When the guide is missing, use `hardware_url`, `expansion_url`, `app_spec_url` or `fallback_url` and record the uncertainty. Prefer the original build checkout when available. Verify signatures against the module README and native implementation before relying on new features.
4. Call `device.probe` with `{"topic":"modules"}` for registered modules and budgets, then select the relevant [hardware queries](docs/mcp/hardware.md). Use the running device for availability, ownership and installed revision. Recheck after hot-plug or a job change.

## Choose a workflow

- Quick experiment or diagnostic → [run a bounded Lua script](docs/mcp/workflow.md#script).
- First end-to-end test → [run the photo App and save a screenshot](docs/mcp/workflow.md#try-a-photo-app-on-esp-mosaico).
- Launcher App, assets or multiple files → [stage, validate and install](docs/mcp/workflow.md#app). For updates, send changed files only.
- UI, sensors, audio, camera, expansion, background or voice integration → [examples and source map](docs/mcp/examples.md).
- Unexpected output, lost receipt, busy resources or stale revision → [diagnosis and recovery](docs/mcp/troubleshooting.md).

Start an App only after checking its manifest and the user's intent. Report the actual job status, validation revision, relevant logs and visual evidence. A job receipt only confirms submission.

## Source of truth

The [protocol adapter](components/lua_modules/lua_module_mcp_server/src/mcp_server_tools.c) defines the wire schemas. The [runtime](components/runtime/claw_lua_runtime/src/claw_lua_runtime.c) owns execution, [App registry](components/runtime/app_registry/src/app_registry.c) owns installation, and [Edge Agent](application/edge_agent/main/app_lua_modules.c) selects modules. Use [the client](tools/mcp_device/client.py) for session handling and [the deployment helper](tools/mcp_device/deploy_app.py) for complete local App trees. No cloud access is required by the firmware.
