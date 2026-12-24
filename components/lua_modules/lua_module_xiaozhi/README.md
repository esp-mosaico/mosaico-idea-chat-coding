# Xiaozhi voice

Xiaozhi voice is enabled by default on supported audio boards. Open Xiaozhi on the device to pair. The conversation panel displays the current code and the official console URL, or binding instructions from a custom service. Scan the console QR code or open the displayed URL, sign in, and enter the code under **Add device**. After confirmation, tap **Start talking** (**Make a wish** in the large-screen wish theme) to open audio. **Later** closes the binding request. If it times out, request a new code. On boards without a screen, start a conversation and read `status()` from the serial console. The device retains its client UUID across restarts. Changing the bootstrap URL selects a separate credential origin.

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
| `status()` | During pairing, includes `activation_code`, `activation_url` and `activation_hint` when available. A completed binding returns to `ready` with `binding_complete=true`. Call `start_conversation()` again to start audio. Returns state, error, generation, uploaded and played Opus frame counts, and the accepted Agent call count for the session. `mqtt_connected` indicates an open MQTT control connection independently of the conversation state. A transport failure can also include `transport_error` with the protocol, TLS, socket and broker response codes. |
| `open_chat()` | Opens an independent subtitle reader for the root job of a foreground App. Use a Lua `<close>` variable. |

The default Router rule invokes `/system/router_scripts/xiaozhi_start.lua` for the `manual / voice / start` trigger. From the serial console, run `auto emit_trigger manual voice start {}`. For an existing custom ruleset, add that match and a `run_script` action in the Rules page. The device opens a microphone subscription and a speaker track for the conversation.

Once enabled and online, the service fetches connection settings in the background. If pairing is required, start a conversation to get a fresh code. When both transports are available, the service connects to MQTT in advance and retries after a disconnect. An idle connection cannot start recording or invoke a tool. Each conversation negotiates a new encrypted UDP channel and releases it, the microphone subscription and the speaker track when it ends. Disabling voice or changing the bootstrap URL also closes MQTT. A WebSocket-only service reuses the discovered settings and opens a new socket per conversation.

On supported boards, **Voice wake-up** is on by default and can be turned off in Services. After first-time binding, start a conversation manually. Once paired and online, the service uses the system microphone slot for local WakeNet detection while idle. It discards that audio without uploading it. Say **你好小智** to hear the local recording **我在** (“I’m here”). Speak when the conversation enters `listening`. Detection pauses for the entire conversation. Changing only this switch leaves the current conversation and background tasks running. On these builds, `status().wake_active` reports active monitoring and `wake_error` reports a detector failure if present. Manual starts remain available.

System UI displays the wake-initiated session when overlays are allowed. Back closes this view and leaves voice active. Use **结束对话** or the AI key to stop it.

With `udp_probe` negotiated, authenticated PING/PONG messages check the audio path during long tool calls. A failed round ends the conversation with `UDP probe timeout`. Servers that omit this capability use the original UDP audio format.

For UDP replies, the worker buffers up to 48 compressed Opus packets, preferring PSRAM. Playback starts when three packets arrive, the 120 ms startup timer expires, or a stop arrives. The worker keeps receiving while the mixer makes room, and applies backpressure when the queue fills. It waits for the audio tail and queued playback before listening again. Ending the session locally discards queued packets.

## Choosing a voice tool

Use `apps` for a single operation that an installed App exposes to voice, such as opening the music player or pausing playback. For multi-step tasks, automation, device diagnostics or scripting, send the complete goal to Claw with the `agent` tool and `action="ask"`. Claw selects its skills and Lua tools, performs the work and returns the result. Xiaozhi can manage sessions and follow up on Claw tasks. The voice tool list is fixed. Lua code and published scripts are unavailable as voice tools.

## Apps

The `apps` tool works with or without the System UI. Call `{"action":"list"}` to discover installed Apps available to voice. Each entry has `app_id`, `display_name`, `run_mode` and `visible`. Use a non-null `next_cursor` as `cursor` to continue. Resolve duplicate names before starting an App. The registry reflects published and removed Apps without adding MCP tools.

The top-level `allow_voice` field in `launcher.json` controls access to the App. It defaults to true for visible foreground Apps and false for hidden or background Apps. Set it explicitly to override that default. Invoking a command also requires that command's own `allow_voice=true`. The App must support the device's hardware and installed modules.

| Action | Behavior |
| --- | --- |
| `list` | Page through eligible Apps. All other actions require an `app_id` from this list. |
| `describe` | Show the App's voice commands, their descriptions, payload fields and automatic start policy. |
| `start` | Launch with the installed manifest arguments or reuse a running instance. The reply includes a job ID and `started` or `already_running`. With `wait_ready=true`, wait up to two seconds for `ready`. Check `status` after `starting`. |
| `status` | Read `running`, `ready`, `stopping` or `stopped`. Only the App can declare readiness. |
| `invoke` | Supply `command` and optional object `payload`. The device validates fields before launch. An offline App requires `auto_start=true` on this command. The tool returns the value supplied by `app.reply`. |
| `command_result` | With the original `app_id` and `command_id`, check a delayed reply during the same voice conversation. A `replied` receipt includes `value`. |
| `stop` | Request cancellation only of an instance started by this voice conversation. Check `status` to confirm exit. |

For example, use `{"action":"start","app_id":"guess_number"}` to start an installed game. Starting a foreground App dismisses the matching voice overlay and updates `last_opened_app`. A busy foreground returns `busy`. A background App can run alongside it and leaves the voice overlay in place. An unreadable entry returns `app_unreadable`. Both kinds can continue after the voice conversation ends.

An `invoke` timeout can return an error receipt with `command_id`. With `not_delivered` the App never took the command and can no longer consume it. With `unknown` it already took the command. Use `command_result` with a fresh RPC ID to check for a late reply. Apps have 30 seconds from admission to reply. Receipts expire after another 30 seconds. If a receipt is unavailable, verify the operation before retrying. The App might already have acted. Every new tool call needs its own RPC ID. Within the current conversation, a bounded history replays the original receipt for an identical retransmission and rejects changes to the tool or arguments under a retained ID. Use a fresh ID to request current status.

## Agent tool

The application injects a voice channel. Xiaozhi owns the MCP conversation, receipts and spoken notifications. The channel handles session commands as a Router responder and delegates prompts through the IM gateway and the device’s message and Agent output rules. Agent Host handles asynchronous admission on its stream worker. The channel matches the original correlation, session, turn and output event before delivering a final reply. Switching the selected session leaves active tasks on their original route.

The IM binding for channel `xiaozhi`, chat `voice` stores the device’s selection in NVS. The shared IM catalog owns the title and source. The Agent persists conversation history. Ordinary voice turns stay out of the catalog. A custom router configuration must forward incoming text to `agent_input` and Agent output to `im_send` on its original route. The default rules `im_any_message_agent` and `agent_out_message` do both.

Call the `agent` MCP tool with a required `action`. Pass only the fields for that action. For example, send `{"action":"ask","text":"Check available memory"}`. If the receipt reports `running` with `task_id=12`, use `{"action":"get_result","task_id":12}` to check that task.

| Action | Arguments | Behavior |
| --- | --- | --- |
| `ask` | Required `text`, optional `claw_session_id` | Submit a task or follow-up. An explicit session ID applies only to this turn. An unknown, private, deleted or busy target rejects the prompt. |
| `get_result` | Optional `task_id` | Read that task or the latest one. The device retains the four latest tasks across voice conversations. |
| `cancel_task` | Required `task_id` | Request an interrupt for this turn only. Check again with `get_result` if the status is `cancelling`. Completed actions cannot be undone. |
| `list_sessions` | Optional `query`, `cursor` | Find public sessions by title substring and page through the results. |
| `create_session` | Optional `title` | Create and select a session without submitting a prompt. |
| `select_session` | Required `claw_session_id` | Select a session for subsequent prompts without sending a message. |

First use selects the new session after the Agent accepts input. A rejected first prompt leaves the selection intact. A `session_error` indicates a problem saving or cleaning up session metadata. Check the session list before continuing the conversation.

Lists filter public sessions before pagination and return `selected_claw_session_id`, up to four `sessions` with `claw_session_id`, `title`, `source` and `current`, and `next_cursor` (null at the end). Resolve duplicate names with the user before selecting by ID. An unnamed voice session takes its title from its first prompt. Web renames are visible to Xiaozhi.

Task receipts include `claw_session_id`, `title`, `task_id`, `status` and `result`. After the 3-second foreground budget, `pending` returns a `task_id` with `claw_session_id=null` while Agent admission is unconfirmed. `running` includes the accepted session ID. Its title and the device selection can still be updating. In either state use `get_result` or `cancel_task` with the task number and a fresh RPC ID. Repeating the original RPC replays its receipt. Look up an accepted task after reconnecting. A `done` result ends one turn. If Claw asks a question, relay the answer with `action="ask"` and the original session ID, even after switching. A permission prompt returns `needs_approval` with the tool and `request_id`. Only a trusted local caller can use `require("agent").session.respond(claw_session_id, request_id, text)` for that request. The final text limit is 4095 bytes.

During `cancelling` a normal result can still arrive. The device waits up to three seconds after requesting the interrupt for confirmation, within the original task deadline. An actor interruption confirms `cancelled`. When the device cannot confirm the outcome, `unknown` means to check the original session before retrying. A successful turn keeps `status="done"` even if `delivery_error` indicates `result_too_large`, `not_delivered` or another output problem. A failed execution reports `execution_error`.

Everyone using the device shares the selected session. Voice can use public Web and IM sessions in the catalog and returns their names and delegated results to the configured Xiaozhi server. Each persistent session keeps its original source. Voice turns reply to their own task. Web continuations of a voice session reply in Web.

After a `pending` or `running` receipt, the device may prompt Xiaozhi to read the result of the latest Agent task. It waits for playback to finish and 1.2 seconds of quiet microphone input. Within 60 seconds of completion, failure or timeout, it attempts one `listen` message with `state="detect"` and `text="agent done N"` in the original conversation. A terminal lookup, cancellation or the end of the conversation suppresses the prompt. Only the latest Agent request can trigger an Agent prompt.

During the prompt turn the device accepts only `agent` with `action="get_result"` for the indicated Agent task. A new user utterance takes precedence. Automatic speech depends on the server accepting the prompt and the model calling the tool. If you hear no result, ask Xiaozhi to check the task or read it on the chat page.

In `xiaozhi.status()` and the `xiaozhi` object in `GET /api/status`, `agent_hint_id` is the most recent task number sent as a prompt in this conversation, or zero. `agent_hint_read` becomes true when the device answers a matching lookup during the prompt turn. Playback is tracked separately by `played_frames`. These fields reset when a new conversation starts.

One Agent task can run for up to 5 minutes. Other voice turns and App commands can proceed after the receipt. Disabling voice or changing the discovery URL drains the connection and tasks and clears results. Task numbers and results are local to the running device and expire on reboot.

## Full-screen system chat

With System UI, tap the voice button on Home (**小智**, **AI**, or **许个愿吧** / **Make a wish** when idle or the current voice status during a conversation on large displays with the wish theme), swipe down from the middle of the top edge inside an LVGL App, or press the board's `button_ai` once. The full-screen page starts or joins the native session. Scroll through the latest 20 turns, tool status and the most recent detached task result. While reading older messages, tap **回到最新** / **Latest** to resume following the conversation. It uses no foreground Lua job. The underlying App keeps running.

Tap **结束对话** or press the key during a conversation to end the displayed session, including a shared one. The page keeps your reading position and continues to show background results after the session ends. Tap **新对话** (**再许一个愿** in the large-screen wish theme) or press the key again to start a new session. The back arrow closes the page and ends only a session started by the page. Accepted background tasks keep running. These shortcuts work independently of Router rules.

## Reading subtitles in a foreground App

A foreground App can open a subtitle reader in its entry script with `local chat <close> = assert(require("xiaozhi").open_chat())`.

- `chat:start()` starts a session or attaches to the running one. A disabled service returns `nil, {code,message}`.
- `chat:poll()` returns `state`, `error`, `generation`, `owned`, `waiting`, `unavailable`, `first`, `sequence`, `more` and optionally `turn`. Clear displayed rows on a generation change or when `first == 0`. Drop IDs below `first`. Replace each changed row by `turn.id`. Poll again while `more` is true. Readers can coalesce changes.
- Each row contains `user` from STT, `reply` assembled from TTS sentence starts, and the most recent device `tool` and `phase` if present. When the server echoes an Agent prompt, its reply starts a new row with an empty `user`. Phases are `running`, `background`, `done`, `failed`, `timeout`, `rejected`, `cancelled` and `undelivered`. The ring stores no tool arguments.
- `chat:poll()` also reports `transport_error` on a transport failure. Its optional `task={id,phase,result,delivery_error?,session_error?}` updates the latest background task independently of subtitles. Its phase can be `pending` before admission. Clear the task on generation change or `task == false`. Ask Xiaozhi to check the task to hear the result.
- `chat:end_conversation()` requests shutdown of the last observed generation, including a shared session. `chat:close()`, scope exit or VM cancellation only stops a generation started by this reader.

The service holds the latest 20 turns in PSRAM, with 767 user bytes and 2047 reply bytes per turn. Longer text ends with an ellipsis at a UTF-8 boundary. Starting another session resets the ring. Disabling the service releases it. Allocation failure sets `unavailable` without preventing voice operation.

## Tool routing

The IM gateway publishes the `agent` action `ask` as a text message. Router sends it to Claw with `agent_input` and returns the reply with `im_send`. Preserve the original channel, chat and session when customizing those rules.

The remaining operations use Router requests with `source="xiaozhi"` and `event_type="tool"`. The App service handles `event_key="apps"` with the original arguments in `event.payload`. Router uses the following internal keys for `agent` actions. These keys are unavailable as standalone MCP tools.

| MCP action | Router `event_key` | `event.payload` |
| --- | --- | --- |
| `get_result` | `get_agent_result` | Optional `task_id` |
| `cancel_task` | `cancel_agent_task` | Required `task_id` |
| `list_sessions`, `create_session`, `select_session` | `agent_sessions` | `action` is `list`, `create` or `select` respectively. Other arguments are unchanged. |

Each has a default responder. An explicit `run_script` action with `reply=true` can replace it. A drop or consuming rule suppresses it. A rule can customize an existing tool but cannot add a voice tool.
