#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Board-local pinned tools. Setup never touches a device; writes remain explicit."""
from pathlib import Path
import json
import subprocess
import sys

BOARD = Path(__file__).resolve().parent
UTILS = BOARD / '.deps/esp-mosaico-utils'
BSP = BOARD / '.deps/esp-mosaico-bsp'
HOST_PYTHON = BOARD / '.deps/host-env/bin/python'
LOCK = json.loads((BOARD / 'utils.lock.json').read_text())


def checkout_revision(path):
    if not (path / '.git').exists():
        raise SystemExit("Run this board's mosaico.py setup first")
    return subprocess.check_output(['git', '-C', str(path), 'rev-parse', 'HEAD'], text=True).strip()


def check_checkout(path, spec):
    if checkout_revision(path) != spec['commit']:
        raise SystemExit(f"{path.name} revision mismatch; expected {spec['commit']}")


def setup_checkout(path, spec):
    git = ['git', '-C', str(path)]
    commit = spec['commit']
    if path.exists():
        if checkout_revision(path) == commit:
            return
        if subprocess.check_output([*git, 'status', '--porcelain'], text=True).strip():
            raise SystemExit(f"{path.name} has local changes; save them before running setup")
    else:
        path.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(['git', 'clone', spec['url'], str(path)], check=True)
    if subprocess.run([*git, 'cat-file', '-e', f'{commit}^{{commit}}'],
                      stderr=subprocess.DEVNULL).returncode != 0:
        subprocess.run([*git, 'fetch', '--no-tags', spec['url'], commit], check=True)
    subprocess.run([*git, 'checkout', '--detach', commit], check=True)
    check_checkout(path, spec)


def setup():
    setup_checkout(UTILS, LOCK)
    setup_checkout(BSP, LOCK['bsp'])
    if not HOST_PYTHON.exists():
        subprocess.run([sys.executable, '-m', 'venv', str(HOST_PYTHON.parent.parent)], check=True)
    subprocess.run([str(HOST_PYTHON), '-m', 'pip', 'install', '-r',
                    str(UTILS / 'ESP-Iris/components/esp_iris/tools/requirements.txt'),
                    'littlefs-python==0.15.0'], check=True)
    print('Mosaico dependencies ready; no device was accessed')


def main():
    args = sys.argv[1:]
    if args == ['setup']:
        setup()
        return 0
    check_checkout(UTILS, LOCK)
    if not HOST_PYTHON.exists():
        raise SystemExit("Run this board's mosaico.py setup to prepare host dependencies")
    # Workspace is selected explicitly, so calling from another cwd cannot
    # accidentally select a different product or download a second Iris copy.
    command = [str(HOST_PYTHON), str(UTILS / 'mosaico-tools/mosaico.py'),
               '--workspace', str(BOARD), *args]
    return subprocess.call(command)


if __name__ == '__main__':
    raise SystemExit(main())
