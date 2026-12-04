# Xiaozhi voice

On an audio board with `CONFIG_APP_XIAOZHI`, the application owns the voice service. In the device Web UI, open **Services → Xiaozhi voice**, enable it and save. The bootstrap URL defaults to the Xiaozhi official service. Select **Start conversation** to see any activation code on that page. Enter the code in your Xiaozhi device console. The device retains its client UUID across restarts. Changing the bootstrap URL selects a separate credential origin.

```lua
local voice = require("xiaozhi")
local accepted, err = voice.start_conversation()
if not accepted then return nil, err end
return voice.status()
```

| Lua call | Result |
| --- | --- |
| `start_conversation()` | Returns `true` on admission. Repeating during an active session keeps that session. |
| `end_conversation()` | Requests session shutdown. Poll `status().state` for `ready`. A healthy MQTT connection stays open. |
| `status()` | Returns state, error, generation, uploaded and played Opus frame counts, and accepted Lua and Agent call counts for the session. `mqtt_connected` indicates an open MQTT control connection independently of the conversation state. A transport failure can also include `transport_error` with the protocol, TLS, socket and broker response codes. |
| `open_chat()` | Opens an independent subtitle reader for the root job of a foreground App. Use a Lua `<close>` variable. |
| `register_script({name, description, path, timeout_ms})` | Exposes a local file as a device MCP tool. A trusted console, service or Router script can register it while voice is enabled and idle. Register application-specific tools again after a firmware restart. |

The default Router rule invokes `/system/router_scripts/xiaozhi_start.lua` for the `manual / voice / start` trigger. From the serial console, run `auto emit_trigger manual voice start {}`. For an existing custom ruleset, add that match and a `run_script` action in the Rules page. The device opens a microphone subscription and a speaker track for the conversation.

Once enabled and online, the service fetches connection settings in the background. If pairing is required, start a conversation to get a fresh code. When both transports are available, the service connects to MQTT in advance and retries after a disconnect. An idle connection cannot start recording or invoke a tool. Each conversation negotiates a new encrypted UDP channel and releases it, the microphone subscription and the speaker track when it ends. Disabling voice or changing the bootstrap URL also closes MQTT. A WebSocket-only service reuses the discovered settings and opens a new socket per conversation.

ESP-Mosaico enables `CONFIG_APP_XIAOZHI_STACK_PSRAM` for the 32 KiB voice stack and `CONFIG_MQTT_TASK_STACK_ON_EXTERNAL_MEMORY` for all ESP-MQTT client stacks on that board. The voice option requires external FreeRTOS stacks and flash auto-suspend because discovery reads and writes NVS. Without this option the voice stack stays internal. A required PSRAM stack that cannot be allocated prevents the corresponding task from starting. Task control blocks and synchronization objects still use internal memory.

With `udp_probe` negotiated, authenticated PING/PONG messages check the audio path during long tool calls. A failed round ends the conversation with `UDP probe timeout`. Servers that omit this capability use the original UDP audio format.

For UDP replies, the worker buffers up to 48 compressed Opus packets, preferring PSRAM. Playback starts when three packets arrive, the 120 ms startup timer expires, or a stop arrives. The worker keeps receiving while the mixer makes room, and applies backpressure when the queue fills. It waits for the audio tail and queued playback before listening again. Ending the session locally discards queued packets.

The cloud can discover tools while MQTT is idle. Changing the list of registered scripts or their descriptions refreshes the control connection. The built-in `read_device_status` tool and registered Lua scripts receive an `args` table and return a JSON-encodable inline result to the originating session. An unfinished script is cancelled when the conversation ends.

The following device MCP tools use the configured ESP-Claw Agent.

- `ask_agent({text=...})` starts a dedicated ephemeral session. The final answer is returned directly if available within 3 seconds. Otherwise a receipt with `task_id` and `status="running"` releases the voice turn. A lost connection or leaving the App also releases the turn. Look up the accepted task before submitting again.
- `get_agent_result({task_id=...})` returns the task number, status and available result. Omit the number to read the latest task. The newest four tasks remain in device memory across voice sessions. The final text limit is 4095 bytes.
- `cancel_agent_task({task_id=...})` requests cancellation of a specific task. A `cancelling` status can be checked again. Completed actions cannot be undone.

One Agent task can run for up to 5 minutes. Other voice turns and Lua tools can proceed after the receipt. Disabling voice or changing the discovery URL drains the connection and tasks and clears results. Task numbers and results are local to the running device and expire on reboot.

## Full-screen system chat

With System UI, tap **小智** or **AI** on Home, swipe down from the middle of the top edge inside an LVGL App, or press the board's `button_ai` once. The full-screen page starts or joins the native session. Scroll through the latest 20 turns, tool status and the most recent detached task result. Tap **查看上文** to page up and **回到最新** to follow again. It uses no foreground Lua job. The underlying App keeps running.

Tap **结束对话** or press the key during a conversation to end the displayed session, including a shared one. The page keeps your reading position and continues to show background results after the session ends. Tap **新对话** or press the key again to start a new session. The back arrow closes the page and ends only a session started by the page. Accepted Agent tasks keep running. These shortcuts work independently of Router rules.

## Foreground conversation

On an LVGL board, open **小智对话** from Launcher or call `require("app").start("xiaozhi_chat")` in a local Router rule. The App uses the existing voice settings.

- `chat:start()` starts a session or attaches to the running one. A disabled service returns `nil, {code,message}`.
- `chat:poll()` returns `state`, `error`, `generation`, `owned`, `waiting`, `unavailable`, `first`, `sequence`, `more` and optionally `turn`. Clear displayed rows on a generation change or when `first == 0`. Drop IDs below `first`. Replace each changed row by `turn.id`. Poll again while `more` is true. Readers can coalesce changes.
- Each row contains `user` from STT, `reply` assembled from TTS sentence starts, and the most recent device `tool` and `phase` if present. Phases are `running`, `background`, `done`, `failed`, `timeout`, `rejected`, `cancelled` and `undelivered`. The ring stores no tool arguments.
- `chat:poll()` also reports `transport_error` on a transport failure. Its optional `task={id,phase,result}` updates the latest background task independently of subtitles. Clear the task on generation change or `task == false`. The App displays the result automatically. Ask Xiaozhi to check the task to hear it.
- `chat:end_conversation()` requests shutdown of the last observed generation, including a shared session. `chat:close()`, scope exit or VM cancellation only stops a generation started by this reader.

The service holds the latest 20 turns in PSRAM, with 767 user bytes and 2047 reply bytes per turn. Longer text ends with an ellipsis at a UTF-8 boundary. Starting another session resets the ring. Disabling the service releases it. Allocation failure sets `unavailable` without preventing voice operation. Chat subtitles are never written to device storage by the service or App.
