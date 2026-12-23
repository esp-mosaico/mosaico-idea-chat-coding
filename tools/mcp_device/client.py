#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Small standard-library client for the device's 2025 Streamable HTTP profile."""
from __future__ import annotations
import argparse
import base64
import json
import time
from http.client import HTTPConnection, HTTPSConnection
import urllib.parse
import zlib


class DeviceMCP:
    def __init__(self, url: str, timeout: float = 12):
        address = urllib.parse.urlsplit(url)
        host = address.hostname
        if not host or address.scheme not in {'http', 'https'}:
            raise ValueError('Expected an HTTP(S) device URL')
        authority = f'[{host}]' if ':' in host else host
        self.status_url = urllib.parse.urlunsplit((address.scheme, authority, '/api/status', '', ''))
        port = address.port or 18791
        self.url = urllib.parse.urlunsplit((address.scheme, f'{authority}:{port}', '/mcp', '', ''))
        self.timeout = timeout
        connection = HTTPSConnection if address.scheme == 'https' else HTTPConnection
        self._http = connection(host, port, timeout=timeout)
        self.session = None
        self.request_id = 0
        self.protocol = '2025-11-25'
        self.timings = []
        self.rpc('initialize', dict(protocolVersion=self.protocol, capabilities={},
                                   clientInfo=dict(name='esp-claw-device-tools', version='1')))
        self.rpc('notifications/initialized', notification=True)

    def _exchange(self, method, headers, body=None):
        # Reuse the session socket. Never replay a request after an ambiguous transport failure.
        try:
            self._http.request(method, '/mcp', body, headers)
            with self._http.getresponse() as response:
                data = response.read()
                if not 200 <= response.status < 300:
                    raise RuntimeError(f'MCP HTTP {response.status} {response.reason}')
                self.session = response.headers.get('Mcp-Session-Id', self.session)
                return data
        except Exception:
            self._http.close()
            raise

    def rpc(self, method: str, params: dict | None = None, *, notification: bool = False):
        body = dict(jsonrpc='2.0', method=method)
        if not notification:
            self.request_id += 1
            body['id'] = self.request_id
        if params is not None:
            body['params'] = params
        headers = {'Content-Type': 'application/json', 'Accept': 'application/json, text/event-stream'}
        if self.session:
            headers.update({'Mcp-Session-Id': self.session, 'MCP-Protocol-Version': self.protocol})
        started = time.monotonic()
        data = self._exchange('POST', headers, json.dumps(body, ensure_ascii=False).encode())
        self.timings.append(dict(method=method, tool=(params or {}).get('name'), milliseconds=(time.monotonic() - started) * 1000))
        if not data:
            return None
        result = json.loads(data)
        if 'error' in result:
            raise ValueError(result['error'])
        return result['result']

    def call(self, name: str, arguments: dict | None = None, *, allow_error: bool = False):
        result = self.rpc('tools/call', dict(name=name, arguments=arguments or {}))
        if result.get('isError') and not allow_error:
            raise RuntimeError(result.get('structuredContent', result))
        value = result['structuredContent']
        if not isinstance(value, dict):
            raise ValueError('2025 MCP structuredContent must be an object')
        return value

    def upload(self, name: str, source: str, chunk_bytes: int = 4096):
        # Split on Python character boundaries, but offsets remain UTF-8 byte counts.
        chunks, chunk, size = [], '', 0
        for char in source:
            width = len(char.encode())
            if size + width > chunk_bytes:
                chunks.append(chunk)
                chunk, size = '', 0
            chunk += char
            size += width
        chunks.append(chunk)
        offset = 0
        for i, chunk in enumerate(chunks):
            result = self.call('lua.upload', dict(name=name, content=chunk, offset=offset, final=i == len(chunks) - 1))
            offset = result['next_offset']
        return result

    def screenshot(self, job_id: str) -> bytes:
        result = self.rpc('tools/call', dict(name='device.screenshot', arguments=dict(job_id=job_id)))
        if result.get('isError'):
            raise RuntimeError(result.get('structuredContent', result))
        for item in result['content']:
            if item['type'] == 'image' and item['mimeType'] == 'image/jpeg':
                return base64.b64decode(item['data'], validate=True)
        raise ValueError('Missing JPEG screenshot')

    def stage_app(self, app_id: str, files: dict[str, bytes], expected_revision: str | None = None):
        """Stage an entire desired tree in a fresh project. Return validation for review before installation."""
        project = dict(app_id=app_id)
        source = {} if expected_revision is None else dict(expected_revision=expected_revision)
        inventory = self.call('app.project', dict(project, action='begin', **source))
        if 'manifest' not in inventory:
            inventory = self.call('app.project', dict(project, action='files'))
        if expected_revision is None and inventory['files']:
            raise ValueError('Project already contains files, finish or discard it before staging')
        manifest = inventory['manifest']
        wanted = {path: dict(bytes=len(data), crc32=f'{zlib.crc32(data):08x}') for path, data in files.items()}
        # Remove replaced entries first so a full package still has room for .part files.
        for path in sorted(manifest):
            if wanted.get(path) != manifest[path]:
                self.call('app.project', dict(project, action='delete_file', path=path))
        chunk_size = self.call('device.describe')['max_chunk_bytes']
        for path, data in sorted(files.items()):
            if manifest.get(path) == wanted[path]:
                continue
            for pos in range(0, max(1, len(data)), chunk_size):
                chunk = data[pos:pos + chunk_size]
                end = pos + len(chunk)
                receipt = self.call('app.upload', dict(project, path=path, encoding='base64',
                    content=base64.b64encode(chunk).decode('ascii'), offset=pos, final=end == len(data)))
                if receipt['next_offset'] != end:
                    raise ValueError(f'Unexpected upload cursor for {path}')
        checked = self.call('app.project', dict(project, action='files'))
        if checked['manifest'] != wanted:
            raise ValueError('Staging differs from local package')
        result = self.call('app.validate', project)
        if result['revision'] != checked['revision']:
            raise ValueError('Staging changed during validation')
        return result

    def wait(self, job_id: str, timeout: float = 12):
        deadline = time.monotonic() + timeout
        while True:
            job = self.call('job.status', dict(job_id=job_id), allow_error=True)
            if job.get('status') in {'done', 'failed', 'timeout', 'stopped'}:
                return job
            if time.monotonic() >= deadline:
                raise TimeoutError(f'Job still active: {job_id}')
            time.sleep(.03)

    def close(self):
        try:
            if self.session:
                self._exchange('DELETE', {'Mcp-Session-Id': self.session, 'MCP-Protocol-Version': self.protocol})
        finally:
            self._http.close()
            self.session = None


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('url')
    parser.add_argument('tool', nargs='?')
    parser.add_argument('arguments', nargs='?', default='{}')
    args = parser.parse_args()
    client = DeviceMCP(args.url)
    try:
        value = client.call(args.tool, json.loads(args.arguments)) if args.tool else client.rpc('tools/list')
        print(json.dumps(value, ensure_ascii=False, indent=2))
    finally:
        client.close()
