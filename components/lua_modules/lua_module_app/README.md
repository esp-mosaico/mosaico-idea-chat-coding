# App packages

`local app = require("app")` manages installed App packages and exchanges commands with running Apps.

## API

| Function | Purpose |
| --- | --- |
| `app.publish(id)` | Publish an existing package; return `{app_id=id}` or `nil, err`. |
| `app.remove(id)` | Remove a stopped DATA App without an operation approval prompt. |
| `app.install_staged(id)` | Install the current job's staged package and return its revision. |
| `app.staged_revision()` | Return the current job's staged package revision. |
| `app.list()` | Return installed App registry entries (`app_id`, `display_name`, `manage_mode`, `directory`, `entry`, `run_mode`, `allow_voice`, `visible`, `running`). |
| `app.start(id, opts?)` | Launch an installed App with the desktop Launcher lifecycle; return `{app_id, job_id, status="accepted"}` or `nil, err`. |
| `app.stop(id?)` | Stop a running desktop App (`id`, or the active foreground App when omitted); return `{app_id, status="stopping"}` or `nil, err`. |
| `app.status(job_id)` | Return a desktop App job's status and terminal result/error snapshot (`job_id` from `app.start`), or `nil, err`. |
| `app.ready()` | Signal that the App root is ready to receive commands. |
| `app.revision(id)` | Return a package's published revision. |
| `app.send_command(target_id, command, payload?, opts?)` | Send a command and return an admission receipt. |
| `app.receive_command()` | Take the next command from the running App's inbox. |
| `app.reply(command_id, value?)` | Return a requested command reply. |
| `app.command_result(id)` | Return a command's status and optional reply value. |

## Commands to a running App

A foreground or background App can call `app.send_command(target_id, command, payload, {reply=true})`. Its manifest identity is inherited by its workers. The target's manifest authorizes each command. Success returns an admission receipt. Asking for a reply adds a `command_id`.

The target root waits for `"inbox"`, takes `app.receive_command()` and processes `command` and `payload`. Use `app.reply(message.command_id, value)` when a reply was requested. The sender queries `app.command_result(id)` for `status` and the optional reply `value`. Messages stay with the original target instance. An offline target returns `not_running`, a full inbox returns `full` and an unauthorized source returns `denied`. An accepted message may still end with `not_delivered` or `unknown` if the target exits. Check the application's actual state before repeating a command with side effects.

`app.list()` returns an array of `{app_id, display_name, manage_mode, directory, entry, run_mode, allow_voice, visible, running}` where `manage_mode` is `"runtime"` or `"readonly"`, `run_mode` is `"foreground"` or `"background"`, and `running` indicates whether an instance is currently active. Store Apps are installed, updated and removed through the [`pkg` module](../lua_module_pkg/README.md).

`app.start(id, opts?)` launches an installed App through the shared desktop Launcher host context (using its manifest default `args` unless `opts.args` overrides them). By default `opts.replace` is `true`, replacing any active foreground desktop App so Agent-opened Apps and touch-launched Apps switch seamlessly; pass `{replace = false}` to fail with `code = "busy"` when a foreground App is already running. `app.stop(id?)` cancels a running desktop App (or the current foreground desktop App when `id` is omitted, returning to home), and `app.status(job_id)` queries a desktop App job's snapshot (including failure details when an App exits with an error). All three return `{...}` or `nil, {code, message}`, require no confirmation prompt, and are rejected with `code = "denied"` from inside running Apps or MCP scripts.

`require("app").publish(id)` validates a complete existing DATA App package and
refreshes its native registry. `require("app").remove(id)` removes a stopped DATA App and
refreshes the registry immediately. Running Apps return `busy`. Firmware-baked SYSTEM
Apps return `readonly_app`. Any Lua script with access to this module can call
`app.publish` and `app.remove` without a confirmation prompt. Check the target ID first.

Both functions accept an id matching `[A-Za-z0-9_-]`, 1..63 bytes, and return
`{app_id=id}` or `nil, {code,message}`. Invalid arguments raise Lua errors.
File operations belong to `storage`; publishing does not create a manifest or download files.
Calls block until the registry operation finishes; a busy registry can return a timeout.
Deletion may be partial if storage fails; do not automatically retry an entire script.

```lua
return require("app").start("hello_app")
```
App publication (`app.publish`) updates the registry only and does not launch the App.

Xiaozhi uses the `apps` tool to discover, start, query and stop foreground and background Apps, including on devices without a Launcher. Set the top-level boolean `allow_voice` in `launcher.json` to opt in or out. By default only visible foreground Apps are available to voice. A background App has its own quota, leaves the voice UI open and can coexist with a foreground App. Only the conversation that started the instance can stop it. The root job can call `app.ready()` once its handlers are usable. It returns `true` or `nil, {code,message}`. A worker or ordinary script receives `denied`.

Grant voice access to each command separately. A command's `auto_start` allows a validated invocation to start an offline App. Both command flags default to false. This manifest fragment exposes one operation on a hidden background App.

```json
{"visible":false,"run_mode":"background","allow_voice":true,"commands":{"get_temperature":{"allow_voice":true,"auto_start":true,"description":"Read the current room temperature"}}}
```

Only explicitly enabled commands appear in `apps` discovery. Read `app.receive_command()` in the root job, enforce business constraints such as sensor availability, then call `app.reply(message.command_id, value)`. The voice request waits for that value. An App that exits before consuming a command returns `not_delivered`. Exiting after receipt without replying returns `unknown`. On timeout the original voice conversation can query `apps` with `action="command_result"`, `app_id` and the returned `command_id`. An unclaimed command expires at the voice deadline. For a command already received, `app.reply` can still deliver one value within 30 seconds of admission. Check state before repeating an operation. The independent App and native rule allowlists still apply to their own senders.

## MCP App development

Read the repository guide and package spec linked by `device.describe` on the client.
Check `device.probe({topic="modules"})` and `device.probe({topic="display"})` before starting.

Package-local Lua modules beside the entry script load with `require("helper")`;
registered native modules retain precedence. Use `runtime.context().script_path`
to derive the package directory for assets. For the conventional `scripts/main.lua`
entry, `script_path:match("^(.*)/scripts/[^/]+$")` gives the App directory. Join
asset paths with `storage.join_path`; never hard-code a SYSTEM or DATA mount.

1. `app.project({action="begin",app_id=...})` prepares or resumes a session project.
   Include `expected_revision` from `app.list` to seed a fresh project from an installed
   DATA package. Compare the resulting `manifest` by file length and CRC32. Use action
   `delete_file` with a relative `path` to remove obsolete staged files.
2. `app.upload({app_id,path,content,encoding?,offset?,final?})` transfers new and changed files,
   including `launcher.json`, Lua files and assets. Paths are package relative;
   use `encoding="base64"` for binary data. Offset and `next_offset` count decoded
   bytes. Append only at the confirmed cursor; do not retry a lost mutation blindly.
3. `app.project({action="files",app_id=...})` inventories staging. `app.validate({app_id})` checks the
   manifest, entry, referenced icon, quotas and the syntax of every Lua file.
   Manifest errors identify the failing `error.field` and `error.path` where
   applicable. It never executes the package. Keep its `revision`.
4. `app.install({app_id,revision})` creates a DATA App and consumes staging. An
   update also requires `expected_revision` from `app.list({app_id})`. The revision
   is a CRC32 of ordered paths and file contents; it is a concurrency check, not
   authentication. Installing a DATA override of a SYSTEM App is supported.
5. `app.start({app_id,args?,replace?})` uses the same shared native App service as
   Launcher: registered entry and default args, exclusive display, no time limit,
   cooperative cancellation. Supplied args replace the manifest's entire args
   object. Start returns acceptance; inspect `job.status({job_id})` and read
   `job.logs({job_id,since_seq?,max_bytes?})`. Preserve `log_next_seq` and check
   `log_truncated`. Large results remain readable through `job.result`.
6. `job.cancel({job_id})` requests cancellation. Poll for terminal status before
   changing files. `replace=true` can replace this MCP session's work, with a
   bounded cleanup wait; it does not cancel another session's App.
7. `app.remove({app_id,expected_revision})` removes a stopped DATA App. Removing an
   override reveals the baked SYSTEM App. `app.project({action="discard",app_id=...})` only removes the
   current session's staging project.

Installed packages survive MCP session deletion and device reboot. Session DELETE,
expiry reclamation and MCP shutdown cancel session-owned debug jobs; Apps started
from Launcher have their own host identity. App status/log/stop access is scoped
to the originating session. Disconnecting one HTTP request leaves accepted work
running. Retained job history can be evicted; it is not a persistent App history.

Four projects per session, 64 files including staging, 512 KiB/file, 2 MiB/project,
eight path levels and 8192 decoded bytes/chunk are allowed. Lua syntax checking
also follows Runtime's script and VM budgets. Paths use ASCII letters, digits,
underscore, hyphen, dot and slash; dot segments, hidden names, aliases, differing
case spellings, and reserved `.part`/`.old` suffixes are rejected. Incomplete
uploads cannot be installed. Workspace files persist for recovery until discarded.
Visible packages also follow Launcher limits: display names use at most 39 UTF-8
bytes and serialized default args at most 383 bytes. Absolute entry/icon paths
must fit in 255 bytes. Use an explicit short display name for a longer App id.

Running Apps block package publication, installation and removal, including calls
from Lua `app.publish/remove`. Installation validates staging, moves the old DATA
directory to hidden `.<id>.previous`, commits the new directory and refreshes the
registry under its lock. Ordinary failures attempt rollback. A successful install
can report `cleanup_pending=true` if the old backup could not be removed. Power
loss across the two directory renames is not transactional: a remaining hidden
backup blocks another install and must be recovered explicitly. No SYSTEM files
are written and installation never downloads missing firmware capabilities.
