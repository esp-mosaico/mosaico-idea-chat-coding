#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""End-to-end App development over real MCP HTTP, with optional USB screenshots."""
from __future__ import annotations
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import time
from client import DeviceMCP

REPO = Path(__file__).resolve().parents[2]
ICON = REPO / 'application/edge_agent/fatfs_image/system/apps/flappybird/assets/icon.jpg'
MAIN = '''local storage, runtime = require("storage"), require("runtime")
local display, time = require("display"), require("time")
local helper = require("helper")
local root = assert(runtime.context().script_path:match("^(.*)/scripts/[^/]+$"))
local payload
do local file <close> = assert(io.open(storage.join_path(root, "assets/payload.bin"), "rb")); payload = file:read("a") end
assert(#payload == 32768 and payload:byte(1) == 0 and payload:byte(256) == 255)
local bytes = #payload
payload = nil; collectgarbage("collect")
local screen <close> = assert(display.open())
local ctx = screen:getContext("2d")
screen:beginFrame({clear=args.color or "#16375A"})
ctx.font, ctx.fillStyle, ctx.textBaseline = "24px sans-serif", "#ffffff", "top"
ctx:fillText(args.label or "MCP App E2E", 24, 48)
screen:endFrame()
print("MCP_APP_READY", helper.version, bytes)
if args.fail then error("MCP_APP_EXPECTED_FAILURE") end
if args.finite then return {version=helper.version,bytes=bytes,source=runtime.context().source} end
while true do time.sleep_ms(20) end
'''


def verify(url: str, report: Path, wrapper: Path | None, device_id: str | None):
    import urllib.request
    client, stranger = DeviceMCP(url), DeviceMCP(url)
    def device_status():
        with urllib.request.urlopen(client.status_url, timeout=10) as response:
            return json.load(response)
    output = dict(ok=False, checks=[], screenshots=[], before=device_status())
    start = time.monotonic()
    app_id = 'mcp_e2e_' + str(time.time_ns())[-12:]
    output['app_id'] = app_id
    jobs = []
    output['jobs'] = jobs
    report.parent.mkdir(parents=True, exist_ok=True)
    installed = False
    initial_apps = None
    def check(label, condition):
        if not condition:
            raise AssertionError(label)
        output['checks'].append(label)
    def project(version, expected_revision=None):
        manifest = dict(schema_version=1, id=app_id, display_name='MCP App E2E', entry='scripts/main.lua',
                        args=dict(label='MCP App E2E '+version), visible=True, order=-100, icon='assets/icon.jpg')
        files = {
            'scripts/main.lua': MAIN.encode(),
            'scripts/helper.lua': ('return {version=' + json.dumps(version) + '}').encode(),
            'assets/payload.bin': bytes(range(256)) * 128,
            'assets/icon.jpg': ICON.read_bytes(),
            'launcher.json': json.dumps(manifest).encode(),
        }
        return client.stage_app(app_id, files, expected_revision)
    def wait(job_id, terminal=True):
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            value = client.call('job.status', dict(job_id=job_id))
            done = value['status'] in {'done', 'failed', 'stopped', 'timeout'}
            if terminal and done: return value
            if not terminal:
                if done: raise AssertionError('App finished before readiness: '+json.dumps(value))
                if 'MCP_APP_READY' in client.call('job.logs', dict(job_id=job_id))['log']: return value
            time.sleep(.05)
        raise TimeoutError(job_id)
    def launch(**args):
        receipt = client.call('app.start', dict(app_id=app_id, **args))
        check('App asynchronous acceptance', receipt['status'] == 'accepted')
        jobs.append(receipt['job_id'])
        return receipt['job_id']
    def stop(job_id):
        client.call('job.cancel', dict(job_id=job_id))
        check('App cooperative stop', wait(job_id)['status'] == 'stopped')
    def screenshot(name, job_id=None):
        if job_id:
            data = client.screenshot(job_id)
            check('MCP JPEG captured', data.startswith(bytes.fromhex('ffd8')) and data.endswith(bytes.fromhex('ffd9')))
            path = report.parent / (report.stem+'-'+name+'.jpg')
            path.write_bytes(data)
            output['screenshots'].append(dict(path=str(path), sha256=hashlib.sha256(data).hexdigest(), source='device.screenshot'))
            return
        if wrapper is None: return
        path = report.parent / (report.stem + '-' + name + '.png')
        result = subprocess.run([sys.executable, str(wrapper), '--json', 'iris', 'screenshot',
            '--device-id', device_id, str(path)], text=True, capture_output=True, timeout=40)
        if result.returncode:
            output.setdefault('unavailable_optional_captures',[]).append(dict(name=name,reason=result.stderr or result.stdout))
            return
        output['screenshots'].append(dict(path=str(path), sha256=hashlib.sha256(path.read_bytes()).hexdigest()))
    def display_status():
        return client.call('device.probe', dict(topic='display'))
    try:
        description = client.call('device.describe')
        check('App development advertised', description['app_development'])
        for topic in ['spec', 'guide', 'example']:
            reference = client.call('app.reference', dict(topic=topic, max_bytes=128))
            check('firmware matched App '+topic, bool(reference['text']) and len(reference['sha256']) == 64)
        initial_apps = {entry['app_id'] for entry in client.call('app.list')['apps']}
        check('unique test App id', app_id not in initial_apps)
        client.call('app.project', dict(app_id=app_id, action='begin'))
        check('partial package rejected', 'error' in client.call('app.validate', dict(app_id=app_id), allow_error=True))
        for path in ['../escape.lua', 'x//main.lua', 'a.part']:
            check('invalid upload path '+path, 'error' in client.call('app.upload', dict(
                app_id=app_id,path=path,content='return true'), allow_error=True))
        revision = project('v1')['revision']
        check('cross-session project isolation', 'error' in stranger.call('app.project', dict(app_id=app_id, action='files'), allow_error=True))
        check('stale staging revision rejected', 'error' in client.call('app.install', dict(
            app_id=app_id,revision='00000000'), allow_error=True))
        client.call('app.install', dict(app_id=app_id,revision=revision)); installed = True
        entry = client.call('app.list', dict(app_id=app_id))
        check('installed DATA App and revision', entry['revision'] == revision and entry['manage_mode'] == 'runtime')
        check('registered entry belongs to App package', '/apps/'+app_id+'/scripts/main.lua' in entry['entry'])
        first = launch(args=dict(label='MCP App E2E v1')); wait(first, terminal=False)
        logs = client.call('job.logs', dict(job_id=first))
        check('package-local import and binary asset', 'v1' in logs['log'] and '32768' in logs['log'])
        check('incremental App logs', client.call('job.logs', dict(job_id=first,since_seq=logs['log_next_seq']))['log'] == '')
        check('raw display is owned by App job', display_status().get('job_id') == first)
        screenshot('app-running',first)
        for tool in ['job.status','job.logs','job.cancel','device.screenshot']:
            check('cross-session '+tool+' denied', 'error' in stranger.call(tool, dict(job_id=first), allow_error=True))
        before = len(client.timings)
        updated = project('v2', revision)['revision']
        check('incremental update sends only manifest and helper', sum(
            entry['tool'] == 'app.upload' for entry in client.timings[before:]) == 2)
        check('update of running App rejected', 'error' in client.call('app.install', dict(
            app_id=app_id,revision=updated,expected_revision=revision), allow_error=True))
        check('removal of running App rejected', 'error' in client.call('app.remove', dict(
            app_id=app_id,expected_revision=revision), allow_error=True))
        stop(first)
        check('display released after stop', display_status()['state'] != 'busy')
        screenshot('launcher-restored')
        check('stale installed revision rejected', 'error' in client.call('app.install', dict(
            app_id=app_id,revision=updated,expected_revision='00000000'), allow_error=True))
        check('rejected update preserves installed package', client.call('app.list',dict(app_id=app_id))['revision'] == revision)
        client.call('app.install',dict(app_id=app_id,revision=updated,expected_revision=revision))
        check('updated revision registered', client.call('app.list',dict(app_id=app_id))['revision'] == updated)
        finite = launch(args=dict(finite=True))
        result = wait(finite)
        check('updated App structured result', result['status'] == 'done' and result['value']['version'] == 'v2' and result['value']['bytes'] == 32768)
        failed = launch(args=dict(fail=True))
        result = wait(failed)
        check('App failure contains traceback', result['status'] == 'failed' and 'MCP_APP_EXPECTED_FAILURE' in json.dumps(result) and 'stack traceback' in json.dumps(result))
        check('display released on failure', display_status()['state'] != 'busy')
        old = launch(); wait(old, terminal=False)
        new = launch(replace=True); wait(new, terminal=False)
        check('replace waits for previous cleanup', wait(old)['status'] == 'stopped')
        stop(new)
        check('stale uninstall revision rejected', 'error' in client.call('app.remove',dict(
            app_id=app_id,expected_revision=revision),allow_error=True))
        client.call('app.remove',dict(app_id=app_id,expected_revision=updated)); installed = False
        check('App unregistered', app_id not in {a['app_id'] for a in client.call('app.list')['apps']})
        client.call('app.project', dict(app_id=app_id, action='begin'));client.call('app.project', dict(app_id=app_id, action='discard'))
        check('workspace discarded', 'error' in client.call('app.project', dict(app_id=app_id, action='files'),allow_error=True))
        output['after'] = device_status()
        check('device did not reboot', output['before']['boot_id'] == output['after']['boot_id'])
        output['ok'] = True
    except Exception as error:
        output['error'] = f'{type(error).__name__}: {error}'
        raise
    finally:
        cleanup = []
        for job_id in jobs:
            try:
                state = client.call('job.status',dict(job_id=job_id),allow_error=True)
                if state.get('status') in {'queued','running','stopping'}: stop(job_id)
            except Exception as error: cleanup.append(str(error))
        try:
            if installed:
                current = client.call('app.list',dict(app_id=app_id))
                client.call('app.remove',dict(app_id=app_id,expected_revision=current['revision']))
            client.call('app.project', dict(app_id=app_id, action='discard'))
            if initial_apps is not None:
                check('original App catalogue preserved', initial_apps == {a['app_id'] for a in client.call('app.list')['apps']})
        except Exception as error: cleanup.append(str(error))
        for connection in [stranger, client]:
            try: connection.close()
            except Exception as error: cleanup.append(str(error))
        output['cleanup_errors'] = cleanup
        output['ok'] = output['ok'] and not cleanup
        output['duration_seconds'] = round(time.monotonic()-start,3)
        report.parent.mkdir(parents=True,exist_ok=True)
        report.write_text(json.dumps(output,ensure_ascii=False,indent=2)+'\n')
    if not output['ok']: raise RuntimeError('App cleanup failed: '+repr(cleanup))
    print(json.dumps(dict(ok=True,checks=len(output['checks']),report=str(report))))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('url')
    parser.add_argument('--report',type=Path,required=True)
    parser.add_argument('--iris-wrapper',type=Path)
    parser.add_argument('--device-id')
    args = parser.parse_args()
    if bool(args.iris_wrapper) != bool(args.device_id): parser.error('Supply both Iris wrapper and device id')
    verify(args.url,args.report.resolve(),args.iris_wrapper.resolve() if args.iris_wrapper else None,args.device_id)
