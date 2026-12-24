#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Exercise voice admission, MCP discovery and jobs with the production Lua runtime."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
COMPONENTS = REPO / 'components'
RUNTIME = COMPONENTS / 'runtime/claw_lua_runtime'
HOST = Path(os.environ.get('CLAW_LUA_HOST_SUPPORT', RUNTIME / 'test_host'))
MANAGED = REPO / 'application/edge_agent/managed_components'
LUA = MANAGED / 'espressif__lua/lua'
CJSON = MANAGED / 'espressif__cjson/cJSON'
XZ = HERE.parent / 'src'
EDGE = REPO / 'application/edge_agent/main'
ROUTER = COMPONENTS / 'lua_modules/lua_module_router/src'
IM = COMPONENTS / 'lua_modules/lua_module_im/src'
APP = COMPONENTS / 'lua_modules/lua_module_app/src'
REGISTRY = COMPONENTS / 'runtime/app_registry'


def main():
    if not (HOST / 'host_compat.h').is_file():
        raise SystemExit('Set CLAW_LUA_HOST_SUPPORT to the host fixture directory. See .agents/build-and-test.md.')
    with tempfile.TemporaryDirectory(prefix='xiaozhi-') as directory:
        temp = Path(directory)
        binary = temp / 'tools'
        (temp / 'sdkconfig.h').touch()
        includes = [HOST / 'include', LUA, CJSON, XZ, EDGE, ROUTER, IM, APP, REGISTRY / 'include', temp, RUNTIME / 'include',
                    COMPONENTS / 'runtime/agent_host/include', REPO / 'agent-framework/crates/claw-cabi/include']
        includes.append(COMPONENTS / 'media/audio_hub/include')
        includes += [COMPONENTS / 'foundation' / name / 'include' for name in ('claw_utils', 'claw_hw_registry', 'settings')]
        sources = sorted(p for p in LUA.glob('*.c') if p.name not in ('lua.c', 'luac.c', 'onelua.c'))
        sources += [RUNTIME / 'src' / f'claw_lua_{name}.c' for name in
                    ('runtime', 'vm', 'stdlib', 'wait', 'ipc', 'value', 'result', 'buffer', 'development')]
        sources += [ROUTER / f'{name}.c' for name in
                    ('claw_event_router', 'router_execution', 'router_reply', 'router_rules', 'router_template', 'router_compiled')]
        sources += [COMPONENTS / 'foundation/claw_utils/src' / f'{name}.c' for name in
                    ('claw_event', 'claw_event_json', 'claw_result', 'claw_utils_time')]
        sources += [XZ / f'{name}.c' for name in ('claw_xiaozhi_service', 'lua_module_xiaozhi', 'xiaozhi_tasks', 'xiaozhi_settings',
                                                   'xiaozhi_chat', 'xiaozhi_catalog', 'xiaozhi_tools')]
        sources += sorted((REGISTRY / 'src').glob('*.c')) + [APP / 'claw_app_service.c', APP / 'claw_app_voice.c', APP / 'lua_module_app.c']
        sources += [IM / name for name in ('claw_im_catalog.c', 'claw_im_gateway.c', 'claw_im_session_command.c', 'claw_im_public_sessions.c')]
        sources += [COMPONENTS / 'foundation/claw_utils/src/claw_service_ref.c',
                    COMPONENTS / 'foundation/settings/settings_schema.c',
                    COMPONENTS / 'foundation/claw_utils/src/claw_utils_file.c',
                    COMPONENTS / 'foundation/claw_utils/src/claw_json.c', COMPONENTS / 'foundation/claw_utils/src/claw_paths.c',
                    COMPONENTS / 'foundation/claw_hw_registry/src/claw_hw_registry.c',
                    HOST / 'host_platform.c', HOST / 'host_sync.c', CJSON / 'cJSON.c', EDGE / 'app_voice.c']
        regular = [HERE / 'voice_agent_fixture.c', HERE / 'test_tools.c', HERE / 'test_worker.c']
        flags = ['-std=gnu11', '-D_GNU_SOURCE', '-DLUA_32BITS=1', '-g', '-Wall', '-Wextra', '-Werror',
                 '-DCONFIG_APP_XIAOZHI=1',
                 '-DCONFIG_CLAW_LUA_NATIVE_RESERVE_BYTES=65536',
                 '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-ffunction-sections',
                 '-include', str(HOST / 'host_compat.h'), '-include', str(HERE / 'host.h')]
        compiler = [os.environ.get('CC', 'cc'), *flags, *('-I' + str(p) for p in includes), *map(str, sources)]
        subprocess.run([*compiler, '-DCONFIG_APP_XIAOZHI_WAKE_WORD=1', *map(str, regular),
                        '-Wl,--gc-sections', '-Wl,--wrap=claw_lua_ipc_send_typed',
                        '-Wl,--wrap=claw_app_service_receive_command', '-pthread', '-lm', '-ldl', '-o', str(binary)], check=True)
        subprocess.run([str(binary), directory], timeout=30, check=True)
        # Mirror IDF's TEXT embedding in the test-only build.
        fixture = temp / 'catalog.c'
        catalog = (XZ / 'xiaozhi_eval_apps.json').read_text(encoding='utf-8')
        fixture.write_text('const char _binary_xiaozhi_eval_apps_json_start[] = ' +
                           json.dumps(catalog, ensure_ascii=False) + ';\n', encoding='utf-8')
        subprocess.run([*compiler, '-DCONFIG_APP_XIAOZHI_EVAL=1', XZ / 'xiaozhi_eval.c', fixture,
                        HERE / 'test_eval.c', '-Wl,--gc-sections', '-pthread', '-lm', '-ldl', '-o', str(binary)], check=True)
        subprocess.run([str(binary)], timeout=30, check=True)


if __name__ == '__main__':
    main()
