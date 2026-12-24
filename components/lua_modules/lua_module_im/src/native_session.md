# IM session bindings and catalog

`claw_im_public_sessions` provides list, select, create and one-turn targeting for
a trusted channel. It uses the existing catalog and persistent chat binding.
The catalog filters live, visible entries before pagination and checks the selected
ID against the same set. Listings omit chat addresses, Web tokens and history.
Explicit creation selects immediately without submitting input. For first use,
prepare opens a reservation. On actor acceptance, finish records activity and
binds only if the previous selection is unchanged. On rejection it discards only
a newly created, unused reservation. An explicit target bypasses the default binding
for that prompt only. The application serializes these operations on its channel
worker. `claw_im_catalog_try_title` reads the cached title without waiting for a
catalog write. Callers can fall back to the title captured at admission.

The application creates `claw_im_session` with borrowed Agent service and optional
catalog handles, a unique NVS namespace, and a synchronous event publication
callback. The object owns its mutex, chat cursors, selected-session bindings and
pending permission requests. Independent objects share no cursor state. Their
NVS namespaces must be different; the application retains the existing `claw_im`
namespace and binary binding format.

`prepare_input` first selects a pending permission reply; otherwise it opens the
chat's selected session or creates one. Concurrent input for one new chat creates
only one session. A stale persisted session ID is cleared and replaced. Creating
and opening use direct Agent service calls. Cleanup after a failed open releases
the IM mutex before deleting the new session, because the host's deletion callback
can reenter the IM object.

`publish_message` escapes ordinary messages into the single `<message>` wrapper
and attaches native session/request metadata. `/session` commands remain plain
text and do not implicitly create a session. Formatted input is limited to 64 KiB;
oversized routing fields or escaped messages fail before publication. The callback
borrows the event and text until return, runs without the cursor mutex, and must
copy anything it retains. Failed publication is returned without automatic retry.

`claw_im_session_command` handles `/session new`, `list`, `switch <id>` and
`delete <id>`. The caller provides at least `CLAW_IM_SESSION_COMMAND_BYTES` bytes;
a smaller buffer fails before any command effect. The bounded 8 KiB output can represent the complete list of at most 512 sessions;
no 4 KiB adapter truncation is applied. Only trusted router, console and service
contexts may execute these chat-control commands.

`select` opens and validates a session before replacing the binding, so an invalid
ID leaves the current chat and its pending permission reply unchanged. Only trusted
host callers may change bindings. Selections are persistent; open flags and pending requests are process-local and
are not replayed after restart. NVS errors preserve a dirty object: subsequent
calls retry its pending save and fail while storage remains unavailable. Deletion
also refuses to discard unsaved state. Quiesce all ingress and Agent callbacks
before deleting the object, and keep its borrowed services alive until then.

`claw_im_catalog` separately owns web-facing metadata and borrows its configured
Agent service. It does not own transcripts or look up a global session object.
Its read/history APIs preserve the existing durable format and bounded pagination.
Catalog deletion flushes dirty state or returns an error while retaining the
handle. The application's Agent bridge clears IM bindings on accepted deletion.
