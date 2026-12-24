# Run and deploy

Use the session and negotiated protocol headers returned during initialization. The [client](../../tools/mcp_device/client.py) handles both. Read `device.describe` before choosing upload sizes. A request must fit the total JSON limit as well as the chunk limit.

## Script

1. `lua.upload` with `{"name":"hello.lua","content":"print('ready') return {answer=42}","offset":0,"final":true}`. For more chunks, follow `next_offset` in UTF-8 bytes, ending on character boundaries. Retain the published `path`.
2. `lua.check` with that path compiles without running. Check `valid` before `lua.start` with `{"path":"<published path>","args":{},"timeout_ms":5000}`.
3. Observe the job as below. Once all session jobs finish, call `lua.remove` for each published path.

## App

Review the [package spec](../../components/lua_modules/lua_module_app/skills/app_creator/references/app-package-spec.md) and [starter file map](../../components/lua_modules/lua_module_app/examples/app_project_example.lua). Upload each file in the map under its relative path. The Lua template itself returns a table.

1. Read `app.list` with `app_id` to check origin and revision. For a new ID, call `app.project` with `{"action":"begin","app_id":"hello_app"}`. For an existing DATA App, include its exact `expected_revision` to copy it into fresh session staging. Keep that value unchanged through installation.
2. Compare `manifest` returned by the seeded begin or `action="files"` with the desired tree. Entries contain byte length and lowercase CRC32. Remove obsolete files with `action="delete_file"` and `path`. At quota, delete the staged copy of a changed file before replacing it. Installed files remain intact.
3. Use `app.upload` for new and changed files. Include `app_id`, `path`, `content`, `encoding` (`utf8` or `base64`), `offset` and `final`. Send binary chunks separately encoded, with offsets in decoded bytes. Start at zero and follow `next_offset`.
4. Review `app.project` with `action="files"`, then `app.validate`. Check the manifest, entry, assets and all Lua syntax. Stop an owned running instance and wait for cleanup before `app.install` with the validated `revision` and, for updates, the original `expected_revision`. An install consumes staging. Use `action="discard"` to abandon staging.
5. Verify with `app.list` and `app.start` with the installed `app_id`. Supplied `args` replace the manifest arguments. Use `app.remove` with `app_id` and the installed revision as `expected_revision` only when removal is intended. A DATA override can hide a SYSTEM App and removing the override reveals it.

From the repository root, validate a complete directory. Add `--install` to commit it. For incremental installation, include every desired file locally because omitted files are removed from staging.

```sh
python3 tools/mcp_device/deploy_app.py http://DEVICE_IP ./hello_app
python3 tools/mcp_device/deploy_app.py http://DEVICE_IP ./hello_app --install
python3 tools/mcp_device/deploy_app.py http://DEVICE_IP ./hello_app --expected-revision "$REVISION" --install
```

## Try a photo App on ESP-Mosaico

Use Python 3.10 or newer from a trusted checkout of the repository returned by `device.describe`. Start at the repository root. This example uses the [manifest](../../components/lua_modules/lua_module_app/quickstart/launcher.json), [display script](../../components/lua_modules/lua_module_app/quickstart/main.lua), [sample JPEG](../../application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/edu_hub/assets/icon.jpg) and [standard-library client](../../tools/mcp_device/client.py). It installs a temporary hidden App, saves a screenshot on your computer and removes the App. Use an idle device. Replace `DEVICE_IP` with its address.

```sh
PYTHONPATH=tools/mcp_device python3 - http://DEVICE_IP <<'PY'
import json, secrets, sys, time
from pathlib import Path
from client import DeviceMCP

template = Path('components/lua_modules/lua_module_app/quickstart')
sample = Path('application/edge_agent/boards/espressif/esp_mosaico/fatfs_image/apps/edu_hub/assets/icon.jpg')
app_id = 'photo_' + secrets.token_hex(5)
manifest = json.loads((template / 'launcher.json').read_text())
manifest.update(id=app_id, visible=False)
files = {'launcher.json': json.dumps(manifest).encode(),
         'scripts/main.lua': (template / 'main.lua').read_bytes(),
         'assets/photo.jpg': sample.read_bytes()}
c = DeviceMCP(sys.argv[1], timeout=30)
project = dict(app_id=app_id)
revision = job = None
try:
    modules = {m['name'] for m in c.call('device.probe', {'topic': 'modules'})['modules']}
    required = {'display', 'image', 'runtime', 'storage'}
    if required - modules:
        raise RuntimeError(required - modules)
    if c.call('device.probe', {'topic': 'display'})['state'] != 'available':
        raise RuntimeError('Display unavailable')
    if any(a['app_id'] == app_id for a in c.call('app.list')['apps']):
        raise RuntimeError('Choose another App ID')
    checked = c.stage_app(app_id, files)
    print(app_id, checked['revision'], flush=True)
    installed = c.call('app.install', dict(project, revision=checked['revision']))
    revision = installed['revision']
    job = c.call('app.start', project)['job_id']
    for _ in range(30):
        if 'PHOTO_APP_READY' in c.call('job.logs', {'job_id': job})['log']:
            image = Path(app_id + '.jpg')
            image.write_bytes(c.screenshot(job))
            print(image)
            break
        status = c.call('job.status', {'job_id': job})
        if status['status'] in ('done', 'failed', 'timeout', 'stopped'):
            raise RuntimeError(status)
        time.sleep(0.2)
    else:
        raise TimeoutError(job)
finally:
    try:
        if job:
            c.call('job.cancel', {'job_id': job}, allow_error=True)
            c.wait(job)
        if revision:
            c.call('app.remove', dict(project, expected_revision=revision))
        c.call('app.project', dict(project, action='discard'))
    finally:
        c.close()
PY
```

For your own App, change the display script and supply a JPEG from your project. To keep the App installed, omit the `app.remove` call and set `visible=True` for Launcher access. If the connection fails during installation or cleanup, use the printed ID and revision to [check the installed state](troubleshooting.md) before retrying.

## Observe any job

- `job.status` lists session jobs when called without arguments. Pass `job_id` to poll one. Read `job.logs` with the previous decimal-string `log_next_seq` as `since_seq`. Watch for `log_truncated`.
- While the foreground job is running, use `device.screenshot` with its `job_id`. Read the JPEG from the MCP image content item or call `client.screenshot(job_id)`. A screenshot represents the App surface and may omit system overlays.
- Read `job.result` before result expiry. For spilled results concatenate `text` using `next_offset` until `has_more` is false. Check terminal status and error fields.
- `job.cancel` requests cooperative cancellation. Wait for terminal state before reusing hardware. Session DELETE cancels debug jobs. Installed Apps persist. Discard unused staging before closing.
