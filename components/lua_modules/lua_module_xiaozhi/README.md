# Xiaozhi voice

Xiaozhi voice is enabled by default on audio boards built with `CONFIG_APP_XIAOZHI`. Open Xiaozhi on the device to pair. The conversation panel displays the current code and the official console URL, or binding instructions from a custom service. Scan the console QR code or open the displayed URL, sign in, and enter the code under **Add device**. After confirmation, tap **Start talking** (**Make a wish** in the large-screen wish theme) to open audio. **Later** closes the binding request. If it times out, request a new code. On boards without a screen, start a conversation and read `status()` from the serial console. The device retains its client UUID across restarts. Changing the bootstrap URL selects a separate credential origin.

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
| `status()` | During pairing, includes `activation_code`, `activation_url` and `activation_hint` when available. A completed binding returns to `ready` with `binding_complete=true`. Call `start_conversation()` again to start audio. Returns state, error, generation, uploaded and played Opus frame counts, and accepted Lua and Agent call counts for the session. `mqtt_connected` indicates an open MQTT control connection independently of the conversation state. A transport failure can also include `transport_error` with the protocol, TLS, socket and broker response codes. |
| `open_chat()` | Opens an independent subtitle reader for the root job of a foreground App. Use a Lua `<close>` variable. |
| `publish_script({name, description, path, timeout_ms, parameters, async, arguments})` | Publishes a standalone local Lua text file as a device MCP tool. Returns a publication receipt with `status="published"`, `name`, `revision`, `parameters`, `direct_call` and (for asynchronous scripts) `async_call`, or `nil, {code,message}`. The published version survives reboot. |
| `list_scripts(cursor?)` | Lists persistent scripts with name, description, revision and async support. Pass the returned `next_cursor` to fetch another page. An absent cursor in the reply marks the last page. On `invalid_cursor`, restart from the first page. |
| `unpublish_script(name)` | Removes a published tool from the live catalogue and storage. Returns `true` on success, or `nil, {code,message}`. Already accepted jobs finish with their original version. |
| `register_script({name, description, path, timeout_ms, parameters, async})` | Persists or replaces a named device MCP tool. Only the first three fields are required. Returns `true` or `nil, {code,message}`. Invalid Lua argument types raise errors. |

The default Router rule invokes `/system/router_scripts/xiaozhi_start.lua` for the `manual / voice / start` trigger. From the serial console, run `auto emit_trigger manual voice start {}`. For an existing custom ruleset, add that match and a `run_script` action in the Rules page. The device opens a microphone subscription and a speaker track for the conversation.

Once enabled and online, the service fetches connection settings in the background. If pairing is required, start a conversation to get a fresh code. When both transports are available, the service connects to MQTT in advance and retries after a disconnect. An idle connection cannot start recording or invoke a tool. Each conversation negotiates a new encrypted UDP channel and releases it, the microphone subscription and the speaker track when it ends. Disabling voice or changing the bootstrap URL also closes MQTT. A WebSocket-only service reuses the discovered settings and opens a new socket per conversation.

ESP-Mosaico enables `CONFIG_APP_XIAOZHI_STACK_PSRAM` for the 32 KiB voice stack and `CONFIG_MQTT_TASK_STACK_ON_EXTERNAL_MEMORY` for all ESP-MQTT client stacks on that board. The voice option requires external FreeRTOS stacks and flash auto-suspend because discovery reads and writes NVS. Without this option the voice stack stays internal. A required PSRAM stack that cannot be allocated prevents the corresponding task from starting. Task control blocks and synchronization objects still use internal memory.

ESP-Mosaico also builds `CONFIG_APP_XIAOZHI_WAKE_WORD`. On supported boards, **Voice wake-up** is on by default and can be turned off in Services. After first-time binding, start a conversation manually. Once paired and online, the service uses the system microphone slot for local WakeNet detection while idle. It discards that audio without uploading it. Say **你好小智** to hear the local recording **我在** (“I’m here”). Speak when the conversation enters `listening`. Detection pauses for the entire conversation. Changing only this switch leaves the current conversation and background tasks running. On these builds, `status().wake_active` reports active monitoring and `wake_error` reports a detector failure if present. Manual starts remain available.

System UI displays the wake-initiated session when overlays are allowed. Back closes this view and leaves voice active. Use **结束对话** or the AI key to stop it.

With `udp_probe` negotiated, authenticated PING/PONG messages check the audio path during long tool calls. A failed round ends the conversation with `UDP probe timeout`. Servers that omit this capability use the original UDP audio format.

For UDP replies, the worker buffers up to 48 compressed Opus packets, preferring PSRAM. Playback starts when three packets arrive, the 120 ms startup timer expires, or a stop arrives. The worker keeps receiving while the mixer makes room, and applies backpressure when the queue fills. It waits for the audio tail and queued playback before listening again. Ending the session locally discards queued packets.

## Desktop Apps

On a board with the System UI Launcher, ask Xiaozhi to open an installed App by its display name. The native `desktop_apps` tool accepts `{"action":"list"}` and returns visible foreground Apps with their `app_id` and `display_name`. Pass a non-null `next_cursor` as `cursor` to read the next page. Then call it with `{"action":"open","app_id":"guess_number"}` for an installed App with that ID.

The desktop service starts the installed entry with its manifest arguments. The reply includes a job ID and `started` or `already_running`. A different foreground owner returns `busy`. An unreadable entry file returns `app_unreadable` and leaves the current screen in place. Opening an App dismisses the matching voice overlay, and the App keeps running after the conversation ends. The registry is available again after reboot. The `last_opened_app` field in voice status identifies the most recent successful open in the current conversation. If a published script already owns the tool name at upgrade, the native tool advertises a numbered suffix. The same rule applies to the four Lua control tools. Use their advertised names and the exact call in each publication receipt.

Use `desktop_apps` with the following actions and an installed visible foreground `app_id`. Use `list` without an ID to resolve a name.

| Action | Behavior |
| --- | --- |
| `describe` | List the commands the App exposes to voice, including their descriptions, payload fields and automatic start policy. |
| `open` | Launch or reuse an instance. `started` acknowledges admission. With `wait_ready=true`, wait up to two seconds for `ready`. Check `status` after `starting`. |
| `status` | Read `running`, `ready`, `stopping` or `stopped`. Only the App can declare readiness. |
| `invoke` | Supply `command` and optional object `payload`. The device validates fields before launch. An offline App requires `auto_start=true` on this command. The tool returns the value supplied by `app.reply`. |
| `command_result` | With the original `app_id` and `command_id`, check a delayed reply during the same voice conversation. A `replied` receipt includes `value`. |
| `close` | Request cancellation only of an App started by this voice conversation. Check `status` to confirm exit. |

An `invoke` timeout can return an error receipt with `command_id`. With `not_delivered` the App never took the command and can no longer consume it. With `unknown` it already took the command. Use `command_result` with a fresh RPC ID to check for a late reply. Apps have 30 seconds from admission to reply. Receipts expire after another 30 seconds. If a receipt is unavailable, verify the operation before retrying. The App might already have acted. Every new tool call needs its own RPC ID. Within the current conversation, a bounded history replays the original receipt for an identical retransmission and rejects changes to the tool or arguments under a retained ID. Use a fresh ID to request current status.

## Lua tools

Xiaozhi can discover tools while MQTT is idle and call them during a conversation. Calling a script by its registered name returns the JSON value directly when it finishes during the foreground wait. A script published with `async=true` may return a running receipt instead. Ending the conversation cancels a call that is still in the foreground. The built-in `read_device_status` reports the chip, firmware, reset reason and uptime. Its optional boolean `include_memory` defaults to `false`.

| Device MCP tool | Inputs and behavior |
| --- | --- |
| `lua_exec` | Takes a registered `script` and optional `args`. For `async=true` the foreground wait defaults to 3000 ms. Set `yield_time_ms=0` to wait for completion. Other scripts always wait. Returns a job snapshot with `value` on success or a running receipt with `job_id` and `task_id`. |
| `lua_run` | Takes an `async=true` script and optional `args`. Returns a receipt immediately. Both launch tools accept a positive `timeout_ms` up to the registered limit. |
| `lua_jobs` | Use `action="list"` for retained voice jobs, `"get"` or `"tail"` with a string `job_id` for a snapshot or logs. Logs require a retained runtime record. Optional `since_seq` is a decimal string and `max_bytes` is 1..1024. |
| `lua_stop` | Requests cancellation by string `job_id`. Check the returned status. |

For example, Xiaozhi can call `lua_run` with `{"script":"read_device_status","args":{"include_memory":true}}`. Each eligible script advertises background support and its inputs in its own tool declaration. The device accepts only listed names. It never takes a script path or source code from this tool.

One background Lua task can run alongside an Agent task and one foreground call, subject to runtime capacity. If the background slot is occupied, a foreground call continues waiting until it finishes or can yield. A second immediate background request returns busy. An accepted background task survives the end of the conversation or a lost connection. Check its status before resubmitting. The newest four background Lua tasks and the latest foreground call remain in memory across conversations. Terminal states are `done`, `failed`, `timeout` and `stopped`. Keep the serialized result within 4095 bytes and the runtime inline limit. If the result exceeds either limit, the receipt keeps the execution status and includes `delivery_error="result_too_large"` instead of the value. This also applies to direct calls by name. Report the status and avoid repeating the action.

### Publish a script for Xiaozhi

Save this file as `countdown.lua` in the DATA root on a device with the `time` module.

```lua
assert(args.seconds >= 1 and args.seconds <= 60, "expected 1 to 60 seconds")
require("time").sleep_ms(args.seconds * 1000)
return {elapsed = args.seconds}
```

When asked to make a script callable by Xiaozhi, save the finished Lua file and call the following through `lua_exec` while voice is enabled. Publication works during a conversation. For a creation request, report the published name and revision. If the user also asked to run the script, pass the actual inputs in the optional `arguments` field, for example `arguments = {seconds = 10}`. Return exactly one of the resulting MCP call descriptions to Xiaozhi for execution. Report execution success only after the direct result or a completed background task.

```lua
local storage = require("storage")
return require("xiaozhi").publish_script({
    name = "countdown",
    description = "按秒倒计时",
    path = storage.join_path(storage.get_root_dir(), "countdown.lua"),
    timeout_ms = 65000,
    async = true,
    parameters = {
        seconds = {type = "integer", description = "时长，1 到 60 秒", required = true},
    },
})
```

Set `async=true` to allow foreground calls to yield and enable `lua_run`. With the example inputs, the receipt contains `direct_call={name="countdown",arguments={seconds=10}}` and `async_call={name="lua_run",arguments={script="countdown",args={seconds=10}}}`. Omit `arguments` to publish without preparing specific inputs. Xiaozhi can then submit `{"script":"countdown","args":{"seconds":10}}`. Only the nested object becomes Lua's global `args`. The direct tool takes `{"seconds":10}`. A connected client can refresh its catalogue on a tool-list change notification. For a newly published asynchronous script, `lua_run` accepts its registered name immediately, including on a cached connection.

- Declare up to six named inputs with `type`, `description` and optional `required=true`. Supported types are `string`, `boolean`, `integer` (signed 32-bit), `number`, `object` and `array`. Describe defaults, units and ranges. Apply defaults and validate ranges and nested values in the script.
- Declared inputs are checked on both call paths. Missing required inputs, wrong types, unknown keys and duplicate keys are rejected before execution. With `async=true` and no declarations the script accepts no inputs. For `register_script`, omitting both `async` and `parameters` preserves the original direct call and its untyped arguments.
- Publication compiles the file and saves its source and declarations together. Each job uses the version it started with. Editing or removing the draft leaves the published version available. Republishing changed content or declarations increments its revision. Retrying an identical publication returns the existing revision. Published scripts use installed Lua modules and should be self-contained. For `publish_script`, omitted parameters declare an empty schema.
- A local console, Router or service script can use `register_script` to save the same persistent snapshot. Both entry points share the catalogue and revision history. Use `unpublish_script` to remove a tool saved through either entry point.
- Use a trusted local file. Names accept letters, digits, underscores, dots and hyphens. Script names and descriptions allow 63 and 159 bytes respectively. Parameter names and descriptions allow 31 and 95 bytes. The timeout defaults to 15000 ms and must be 1–120000 ms.
- The script registry owns immutable declarations, revision checks, the index budget and the private records. Tool discovery only reads the index. A call pins the validated revision before a short-lived reader loads the source. The timeout includes loading. If a commit or read already holds the storage gate, admission reports busy and starts no job. Cancellation during loading prevents Router dispatch. The available storage and index memory budget govern how many scripts fit. MCP clients follow `nextCursor` through tool arrays of up to 14 KiB each. Restart discovery when a catalogue change invalidates a cursor. A failed publication preserves the previous revision. Errors include `index_full`, `storage_full`, `tool_too_large` (a field, parameter count or page limit is exceeded) and `invalid_arguments` (the proposed call inputs fail validation). An idle MQTT connection refreshes after the catalogue changes. Device startup restores published scripts automatically.

## Agent tools

The application injects a voice channel. Xiaozhi owns the MCP conversation, receipts and spoken notifications. The channel handles session commands as a Router responder and delegates prompts through the IM gateway and the device’s message and Agent output rules. Agent Host handles asynchronous admission on its stream worker. The channel matches the original correlation, session, turn and output event before delivering a final reply. Switching the selected session leaves active tasks on their original route.

The IM binding for channel `xiaozhi`, chat `voice` stores the device’s selection in NVS. The shared IM catalog owns the title and source. The Agent persists conversation history. Ordinary voice turns stay out of the catalog. A custom router configuration must forward incoming text to `agent_input` and Agent output to `im_send` on its original route. The default rules `im_any_message_agent` and `agent_out_message` do both.

| Device MCP tool | Behavior |
| --- | --- |
| `ask_agent({text, claw_session_id?})` | Send a task or a follow-up. Omit the ID to use the selected session, creating one on first use. An explicit ID targets only this turn. An unknown, private or deleted target fails. A busy session rejects the prompt without interrupting its turn. |
| `agent_sessions({action, ...})` | `list` accepts a title substring `query` and a `cursor`. `select` requires `claw_session_id`. `create` accepts an optional `title` and selects the new session. Neither change submits a prompt. |
| `get_agent_result({task_id?})` | Read a specific task or the latest one. The device retains the four latest Agent tasks across voice conversations. |
| `cancel_agent_task({task_id})` | Request an interrupt for this turn only. Check again if the status is `cancelling`. History is retained. Completed actions cannot be undone. |

First use selects the new session after the Agent accepts input. A rejected first prompt leaves the selection intact. A `session_error` indicates a problem saving or cleaning up session metadata. Check the session list before continuing the conversation.

Lists filter public sessions before pagination and return `selected_claw_session_id`, up to four `sessions` with `claw_session_id`, `title`, `source` and `current`, and `next_cursor` (null at the end). Resolve duplicate names with the user before selecting by ID. An unnamed voice session takes its title from its first prompt. Web renames are visible to Xiaozhi.

Task receipts include `claw_session_id`, `title`, `task_id`, `status` and `result`. A task taking more than 3 seconds returns `running`. Look up an accepted task after reconnecting. A `done` result ends one turn. If Claw asks a question, relay the answer with `ask_agent` and the original session ID, even after switching. A permission prompt returns `needs_approval` with the tool and `request_id`. Only a trusted local caller can use `require("agent").session.respond(claw_session_id, request_id, text)` for that request. The final text limit is 4095 bytes.

During `cancelling` a normal result can still arrive. The device waits up to three seconds after requesting the interrupt for confirmation, within the original task deadline. An actor interruption confirms `cancelled`. When the device cannot confirm the outcome, `unknown` means to check the original session before retrying. A successful turn keeps `status="done"` even if `delivery_error` indicates `result_too_large`, `not_delivered` or another output problem. A failed execution reports `execution_error`.

Everyone using the device shares the selected session. Voice can use public Web and IM sessions in the catalog and returns their names and delegated results to the configured Xiaozhi server. Each persistent session keeps its original source. Voice turns reply to their own task. Web continuations of a voice session reply in Web.

After a `running` receipt, the device may prompt Xiaozhi to read the result of the latest Agent task or a retained Lua task. It waits for playback to finish and 1.2 seconds of quiet microphone input. Within 60 seconds of completion, failure or timeout, it attempts one `listen` message with `state="detect"` and `text="agent done N"` or `text="lua done JOB_ID"` in the original conversation. A terminal lookup, cancellation or the end of the conversation suppresses the prompt. Only the latest Agent request can trigger an Agent prompt.

During the prompt turn the device accepts only `get_agent_result` for the indicated Agent task or `lua_jobs` with `action="get"` and the indicated Lua `job_id`. A new user utterance takes precedence. Automatic speech depends on the server accepting the prompt and the model calling the tool. If you hear no result, ask Xiaozhi to check the task or read it on the chat page.

In `xiaozhi.status()` and the `xiaozhi` object in `GET /api/status`, `agent_hint_id` is the most recent task number sent as a prompt in this conversation, or zero. `agent_hint_read` becomes true when the device answers a matching lookup during the prompt turn. Playback is tracked separately by `played_frames`. These fields reset when a new conversation starts.

One Agent task can run for up to 5 minutes. Other voice turns and Lua tools can proceed after the receipt. Disabling voice or changing the discovery URL drains the connection and tasks and clears results. Task numbers and results are local to the running device and expire on reboot.

## Full-screen system chat

With System UI, tap the voice button on Home (**小智**, **AI**, or **许个愿吧** / **Make a wish** on large displays with the wish theme), swipe down from the middle of the top edge inside an LVGL App, or press the board's `button_ai` once. The full-screen page starts or joins the native session. Scroll through the latest 20 turns, tool status and the most recent detached task result. While reading older messages, tap **回到最新** / **Latest** to resume following the conversation. It uses no foreground Lua job. The underlying App keeps running.

Tap **结束对话** or press the key during a conversation to end the displayed session, including a shared one. The page keeps your reading position and continues to show background results after the session ends. Tap **新对话** (**再许一个愿** in the large-screen wish theme) or press the key again to start a new session. The back arrow closes the page and ends only a session started by the page. Accepted background tasks keep running. These shortcuts work independently of Router rules.

## Reading subtitles in a foreground App

A foreground App can open a subtitle reader in its entry script with `local chat <close> = assert(require("xiaozhi").open_chat())`.

- `chat:start()` starts a session or attaches to the running one. A disabled service returns `nil, {code,message}`.
- `chat:poll()` returns `state`, `error`, `generation`, `owned`, `waiting`, `unavailable`, `first`, `sequence`, `more` and optionally `turn`. Clear displayed rows on a generation change or when `first == 0`. Drop IDs below `first`. Replace each changed row by `turn.id`. Poll again while `more` is true. Readers can coalesce changes.
- Each row contains `user` from STT, `reply` assembled from TTS sentence starts, and the most recent device `tool` and `phase` if present. When the server echoes an Agent prompt, its reply starts a new row with an empty `user`. Phases are `running`, `background`, `done`, `failed`, `timeout`, `rejected`, `cancelled` and `undelivered`. The ring stores no tool arguments.
- `chat:poll()` also reports `transport_error` on a transport failure. Its optional `task={id,phase,result,delivery_error?,session_error?}` updates the latest background task independently of subtitles. Clear the task on generation change or `task == false`. Ask Xiaozhi to check the task to hear the result.
- `chat:end_conversation()` requests shutdown of the last observed generation, including a shared session. `chat:close()`, scope exit or VM cancellation only stops a generation started by this reader.

The service holds the latest 20 turns in PSRAM, with 767 user bytes and 2047 reply bytes per turn. Longer text ends with an ellipsis at a UTF-8 boundary. Starting another session resets the ring. Disabling the service releases it. Allocation failure sets `unavailable` without preventing voice operation.

## Tool routing

`ask_agent` uses the IM ingress and reply routes. Other business calls use
Router requests with `source="xiaozhi"`, `event_type="tool"` and the registered
script or native command name as `event_key`. Arguments appear in `event.payload`.
The registry pins the selected revision at admission. Only the trusted Router
responder receives the loaded source. The App service handles desktop requests
asynchronously. IM handles public session commands through the voice channel.
The voice worker serves Router-selected lookups and cancellations for its own
receipts. Discovery and audio remain local to the voice service.

An explicit `run_script` with `reply=true` replaces the default tool for that
request. Dropping or consuming the request suppresses the default. The voice
`job_id` is the Router event ID used by get, tail and stop. Reading logs needs
both the Router reply record and the runtime job. Voice history can still return
an inline result after either record expires. The peer never receives a private
result reference.
