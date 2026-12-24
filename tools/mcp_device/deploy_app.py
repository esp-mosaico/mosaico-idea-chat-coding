#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate a complete App directory, optionally installing its exact revision."""
import argparse
import json
from pathlib import Path

from client import DeviceMCP


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('url')
    parser.add_argument('directory', type=Path, help='Complete App tree, including launcher.json')
    parser.add_argument('--expected-revision', help='Seed staging from this installed DATA revision')
    parser.add_argument('--install', action='store_true', help='Commit the validated tree, removing omitted files')
    args = parser.parse_args()
    files = {}
    for item in args.directory.rglob('*'):
        if item.is_symlink():
            parser.error(f'Symlink in package: {item}')
        if item.is_file():
            files[item.relative_to(args.directory).as_posix()] = item.read_bytes()
    if 'launcher.json' not in files:
        parser.error('Missing launcher.json')
    app_id = json.loads(files['launcher.json'])['id']
    client = DeviceMCP(args.url, timeout=30)
    try:
        validation = client.stage_app(app_id, files, args.expected_revision)
        result = validation
        if args.install:
            request = dict(app_id=app_id, revision=validation['revision'])
            if args.expected_revision is not None:
                request['expected_revision'] = args.expected_revision
            result = client.call('app.install', request)
        print(json.dumps(result, ensure_ascii=False, indent=2))
    finally:
        try:
            client.call('app.project', dict(app_id=app_id, action='discard'))
        finally:
            client.close()


if __name__ == '__main__':
    main()
