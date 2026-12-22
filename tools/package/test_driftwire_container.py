#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the `driftwire host` container (packaging/linux/container, docs/design/28 "In a
container"), with no Docker: the entrypoint run against a stand-in driftwire, the HexOS install
script held to the rules HexOS's own catalogue validator applies, and the compose file, the
install script and the Dockerfile agreeing with each other. The image itself is built and run by
smoke.sh in CI's driftwire-cli-linux job.

The HexOS rules are a hand copy of github.com/eshtek/hexos-app-catalog's _lib/contract.ts,
validate.ts and ports.ts as read on 2026-12-22 (branch staging): the catalogue is theirs and may
move, so a rule that changes there is changed here by hand. What a HexOS server does with the
script is checked only on a HexOS server."""
from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
DIR = ROOT / 'packaging' / 'linux' / 'container'

# ---- HexOS's contract, as copied -------------------------------------------------------------
SUPPORTED_VERSIONS = (4, 5, 6, 7)
LOCATIONS = ('ApplicationsPerformance', 'ApplicationsCapacity', 'Downloads', 'Documents', 'Media', 'Photos',
             'Music', 'Movies', 'Shows', 'Videos', 'VirtualizationPerformance', 'VirtualizationCapacity',
             'InstallMedia', 'VirtualDisks')
SPEC = re.compile(r'^(\d+)(MBRAM|GBRAM|GBVRAM|MB|GB|CORE)$|^GPU$|^DISPLAY$')
PERMISSIONS = ('READ_WRITE_LOCATIONS',)
CALL_MACROS = ('IF', 'QUESTION', 'MEMORY', 'CPUS', 'RANDOM_STRING', 'SECRET', 'HOST_PATH', 'MOUNTED_HOST_PATH',
               'LOCATION', 'APP_INSTALLED', 'GPU_CONFIG', 'PARTNER_TOKEN', 'DISPLAY_DEVICES', 'DISPLAY_GPU_PCI',
               'DISPLAY_GPU_CONFIG', 'DISPLAY_PORT', 'INSTANCE', 'PORT')
BARE_MACROS = ('SERVER_LAN_IP', 'SERVER_HOST_ID')
# What every version-6 custom script in the catalogue carries at the top.
CUSTOM_KEYS = {'version', 'custom', 'metadata', 'script', 'requirements', 'app_values'}


def strings(value, path=''):
    if isinstance(value, str):
        yield path, value
    elif isinstance(value, list):
        for i, v in enumerate(value):
            yield from strings(v, f'{path}[{i}]')
    elif isinstance(value, dict):
        for k, v in value.items():
            yield from strings(v, f'{path}.{k}' if path else k)


def hexos_problems(script: dict) -> list[str]:
    """validate.ts's checks that apply to a version-6 custom script with no hooks or widgets."""
    out: list[str] = []
    version = script.get('version')
    if not isinstance(version, int) or version not in SUPPORTED_VERSIONS:
        return [f'version {version!r} is not parsed by the backend']
    req = script.get('requirements')
    declared: set[str] = set()
    if not isinstance(req, dict):
        out.append('requirements block is missing')
        req = {}
    for key in ('permissions', 'specifications', 'locations', 'ports'):
        if not isinstance(req.get(key), list):
            out.append(f'requirements.{key} must be an array')
    for spec in req.get('specifications') or []:
        if not isinstance(spec, str) or not SPEC.match(spec):
            out.append(f'requirements.specifications: {spec!r} is not a valid spec')
    for perm in req.get('permissions') or []:
        if perm not in PERMISSIONS:
            out.append(f'requirements.permissions: {perm!r} is not a known permission')
    for loc in req.get('locations') or []:
        if loc not in LOCATIONS:
            out.append(f'requirements.locations: {loc!r} is not a known location')
        else:
            declared.add(loc)
    for port in req.get('ports') or []:
        if not isinstance(port, int) or isinstance(port, bool) or not 1 <= port <= 65535:
            out.append(f'requirements.ports: {port!r} is not a valid port')

    meta = script.get('script')
    if not isinstance(meta, dict):
        out.append('script block is missing')
        meta = {}
    elif not meta.get('version'):
        out.append('script.version is missing')

    metadata = script.get('metadata')
    if isinstance(metadata, dict):
        for key in ('name', 'description', 'icon', 'version'):
            if not isinstance(metadata.get(key), str) or not metadata[key].strip():
                out.append(f'metadata.{key} is missing')
        icon = metadata.get('icon')
        if isinstance(icon, str) and (re.match(r'^[a-z][a-z0-9+.-]*:', icon) or icon.startswith('/') or '..' in icon):
            out.append(f'metadata.icon: {icon!r} must be a path inside the catalogue repository')

    for i, entry in enumerate(script.get('ensure_directories_exists') or []):
        where = f'ensure_directories_exists[{i}]'
        if not isinstance(entry, dict) or not isinstance(entry.get('path'), str) or not entry['path']:
            out.append(f'{where}: entries must be objects with a path')
            continue
        owner = entry.get('owner')
        if owner is not None and not (isinstance(owner, str) and owner.strip()) and not (
                isinstance(owner, dict) and isinstance(owner.get('user'), str) and owner['user']):
            out.append(f'{where}.owner: must be a username string or {{"user": "apps"}}')
        if 'snapshot' in entry and not (isinstance(entry['snapshot'], dict) and entry['snapshot'].get('id')):
            out.append(f'{where}.snapshot: must be an object with an id')
        if 'network_share' in entry and not isinstance(entry['network_share'], bool):
            out.append(f'{where}.network_share must be a boolean')

    values = script.get('app_values')
    if not isinstance(values, dict):
        out.append('app_values is missing')
        values = {}
    if script.get('network') is not None:
        out.append('network sits outside app_values, so none of its pins are applied')

    if script.get('custom') is True:
        image = values.get('image')
        if not isinstance(image, dict) or not isinstance(image.get('repository'), str) or not image['repository'].strip():
            out.append('app_values.image.repository is missing')
        else:
            tag = image.get('tag') if isinstance(image.get('tag'), str) else ''
            named, _, digest = tag.partition('@')
            if not re.search(r'\d', named) and not digest:
                out.append(f'app_values.image.tag {tag!r} names no version')
            if digest and not re.match(r'^sha256:[0-9a-f]{64}$', digest):
                out.append(f'app_values.image.tag {tag!r}: a pinned digest is sha256: and 64 hex digits')
        if isinstance(meta.get('version'), str) and not re.match(r'^\d+\.\d+\.\d+$', meta['version']):
            out.append(f'script.version {meta["version"]!r} must be x.y.z')

    # Macros: known names, closed argument lists, declared locations, questions that exist.
    questions = {q.get('key') for q in script.get('installation_questions') or [] if isinstance(q, dict)}
    for path, s in strings(script):
        for m in re.finditer(r'\$([A-Z_]+)(\()?', s):
            name, called = m.group(1), m.group(2)
            if called and name not in CALL_MACROS:
                out.append(f'{path}: unknown macro ${name}()')
            elif not called and name in CALL_MACROS:
                out.append(f'{path}: ${name} is used without an argument list')
            elif not called and name not in BARE_MACROS:
                out.append(f'{path}: unknown macro ${name}')
        if s.count('(') != s.count(')') and '$' in s:
            out.append(f'{path}: a macro is never closed')
        for loc in re.findall(r'\$LOCATION\(([^)]*)\)', s):
            if loc not in LOCATIONS:
                out.append(f'{path}: $LOCATION({loc}) is not a known location')
            elif loc not in declared:
                out.append(f'{path}: $LOCATION({loc}) is not in requirements.locations')
        for key in re.findall(r'\$QUESTION\(([^)]*)\)', s):
            if key not in questions:
                out.append(f'{path}: $QUESTION({key}) has no matching question key')

    # ports.ts rule (a): a pin is declared; a host-network app binds ports it does not pin, so
    # requirements.ports is the only record of them and must not be empty.
    pins = [p.get('port_number') for p in values.get('ports') or [] if isinstance(p, dict)]
    for pin in pins:
        if isinstance(pin, int) and pin not in (req.get('ports') or []):
            out.append(f'app_values.ports publishes {pin}, which requirements.ports does not declare')
    if values.get('host_network') is True and not req.get('ports'):
        out.append('a host-network app must list every port it binds in requirements.ports')
    return out


def load_script() -> dict:
    return json.loads((DIR / 'hexos-install.json').read_text(encoding='utf-8'))


def compose_text() -> str:
    return (DIR / 'compose.yaml').read_text(encoding='utf-8')


class HexosInstallScript(unittest.TestCase):
    def test_it_passes_the_catalogue_rules(self):
        self.assertEqual(hexos_problems(load_script()), [])

    def test_the_rules_catch_what_they_are_for(self):
        def broken(change) -> list[str]:
            s = load_script()
            change(s)
            return hexos_problems(s)

        self.assertTrue(broken(lambda s: s.update(version=3)))
        self.assertTrue(broken(lambda s: s['requirements']['locations'].append('Pictures')))
        self.assertTrue(broken(lambda s: s['requirements']['locations'].remove('Photos')))  # used, not declared
        self.assertTrue(broken(lambda s: s['requirements']['specifications'].append('2CPU')))
        self.assertTrue(broken(lambda s: s['requirements'].update(ports=[])))  # host network, no record
        self.assertTrue(broken(lambda s: s['app_values']['image'].update(tag='latest')))
        self.assertTrue(broken(lambda s: s['app_values']['image'].update(tag='latest@sha256:abc')))
        self.assertTrue(broken(lambda s: s['script'].update(version='1.0')))
        self.assertTrue(broken(lambda s: s['app_values']['storage'][0]['host_path_config'].update(path='$LOCATON(Photos)')))
        self.assertTrue(broken(lambda s: s['app_values']['envs'][0].update(value='$QUESTION(label)')))
        self.assertTrue(broken(lambda s: s['metadata'].update(icon='https://example.invalid/icon.svg')))
        self.assertTrue(broken(lambda s: s.update(network={'host_network': True})))

    def test_it_has_the_shape_of_a_custom_app(self):
        s = load_script()
        self.assertTrue(CUSTOM_KEYS <= set(s))
        self.assertIs(s['custom'], True)
        self.assertEqual(s['version'], 6)
        self.assertNotIn('hooks', s)  # nothing of ours runs on the server outside the container

    def test_it_runs_as_the_apps_user_on_the_host_network(self):
        v = load_script()['app_values']
        self.assertIs(v['run_as_custom_user'], True)
        self.assertEqual(v['run_as'], {'user': 568, 'group': 568})
        self.assertIs(v['host_network'], True)
        self.assertNotIn('ports', v)  # nothing is published: the service binds its own ports
        self.assertNotIn('privileged', v)
        self.assertNotIn('capabilities', v)

    def test_the_library_and_the_state_are_host_paths(self):
        s = load_script()
        mounts = {m['mount_path']: m for m in s['app_values']['storage']}
        self.assertEqual(set(mounts), {'/library', '/state'})
        for m in mounts.values():
            self.assertEqual(m['type'], 'host_path')  # never the SMB share mounted from inside
            self.assertEqual(set(m), {'type', 'mount_path', 'host_path_config'})
        self.assertEqual(mounts['/library']['host_path_config']['path'], '$LOCATION(Photos)')
        state = mounts['/state']['host_path_config']['path']
        self.assertTrue(state.startswith('$LOCATION(ApplicationsPerformance)/'))
        self.assertNotIn('Photos', state)  # the keys are never inside the shared folder
        made = {e['path']: e for e in s['ensure_directories_exists']}
        self.assertEqual(made[state]['owner'], {'user': 'apps'})  # 0700 and its own: the host insists
        self.assertIs(made['$LOCATION(Photos)']['network_share'], True)
        self.assertNotIn('owner', made['$LOCATION(Photos)'])  # the library's owner is left alone


class ComposeFile(unittest.TestCase):
    def test_it_matches_the_install_script(self):
        text, v = compose_text(), load_script()['app_values']
        image = re.search(r'^\s+image:\s*(\S+)\s*$', text, re.M).group(1)
        self.assertEqual(image, f"{v['image']['repository']}:{v['image']['tag']}")
        self.assertRegex(text, r'(?m)^\s+user:\s*"568:568"\s*$')
        self.assertRegex(text, r'(?m)^\s+network_mode:\s*host\s*$')
        self.assertNotRegex(text, r'(?m)^\s+ports:')
        self.assertNotRegex(text, r'(?m)^\s+privileged:')
        targets = set(re.findall(r'(?m)^\s+-\s*/\S+:(/\w+)\s*$', text))
        self.assertEqual(targets, {m['mount_path'] for m in v['storage']})
        for env in v['envs']:
            self.assertRegex(text, rf"(?m)^\s+{env['name']}:\s*{re.escape(env['value'])}\s*$")

    def test_the_image_is_still_a_placeholder(self):
        # No image is published (the owner has not said whether or where). When one is, this
        # test goes, and the tag is pinned to a release with its digest.
        v = load_script()['app_values']['image']
        self.assertTrue(v['repository'].startswith('registry.invalid/'))  # RFC 2606: never resolves
        self.assertIn('PLACEHOLDER', compose_text())


class DockerfileText(unittest.TestCase):
    def setUp(self):
        self.text = (DIR / 'Dockerfile').read_text(encoding='utf-8')

    def test_it_ends_as_an_unprivileged_user(self):
        users = re.findall(r'(?m)^USER\s+(\S+)\s*$', self.text)
        self.assertEqual(users, ['568:568'])

    def test_it_agrees_with_the_install_script(self):
        v = load_script()['app_values']
        env = dict(re.findall(r'(?m)^\s*(?:ENV\s+)?([A-Z_]+)=(\S+?)\s*\\?$', self.text))
        self.assertEqual(env['XDG_STATE_HOME'], '/state')
        self.assertEqual(env['HOME'], '/state')
        self.assertEqual(env['DRIFTWIRE_LIBRARY'], '/library')
        self.assertEqual({'/state', '/library'}, {m['mount_path'] for m in v['storage']})
        for port in load_script()['requirements']['ports']:
            self.assertRegex(self.text, rf'(?m)^EXPOSE .*\b{port}/tcp')
        self.assertRegex(self.text, r'(?m)^ENTRYPOINT \["/usr/local/bin/driftwire-container"\]$')
        self.assertNotIn('latest', self.text)

    def test_the_ports_are_the_programs(self):
        # The service's and the relay's defaults, from the code that binds them.
        host = (ROOT / 'src/addons/driftwire/cli/host_cmd.h').read_text(encoding='utf-8')
        service = int(re.search(r'kHostServicePort = (\d+);', host).group(1))
        relay = int(re.search(r'relay_port = (\d+);', host).group(1))
        self.assertEqual(load_script()['requirements']['ports'], [service, relay])


# A driftwire that writes down how it was called and, for `host share`, leaves the file the
# real one leaves (host_cmd.h host_layout: <data>/host/serve/serve.json).
STAND_IN = r'''#!/bin/sh
printf '%s\n' "$*" >> "$CALLS"
if [ "$1 $2" = "host share" ]; then
  [ -n "${SHARE_FAILS:-}" ] && { echo "driftwire: refused" >&2; exit 1; }
  mkdir -p "$XDG_STATE_HOME/driftwire/host/serve"
  echo '{}' > "$XDG_STATE_HOME/driftwire/host/serve/serve.json"
fi
exit 0
'''


class Entrypoint(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        (self.tmp / 'bin').mkdir()
        tool = self.tmp / 'bin' / 'driftwire'
        tool.write_text(STAND_IN, encoding='utf-8')
        tool.chmod(tool.stat().st_mode | stat.S_IXUSR)
        (self.tmp / 'state').mkdir()
        (self.tmp / 'library').mkdir()
        self.calls = self.tmp / 'calls.txt'

    def run_it(self, *args: str, **env: str) -> subprocess.CompletedProcess:
        full = {'PATH': f"{self.tmp / 'bin'}:{os.environ['PATH']}", 'CALLS': str(self.calls),
                'XDG_STATE_HOME': str(self.tmp / 'state'), 'DRIFTWIRE_LIBRARY': str(self.tmp / 'library')}
        full.update(env)
        return subprocess.run(['sh', str(DIR / 'entrypoint.sh'), *args], env=full, capture_output=True, text=True,
                              timeout=30, check=False)

    def called(self) -> list[str]:
        return self.calls.read_text(encoding='utf-8').splitlines() if self.calls.exists() else []

    @unittest.skipIf(os.geteuid() == 0, 'the entrypoint refuses root')
    def test_the_first_start_shares_the_library_then_hosts(self):
        r = self.run_it()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.called(), [f"host share {self.tmp / 'library'} --label Photos", 'host'])

    @unittest.skipIf(os.geteuid() == 0, 'the entrypoint refuses root')
    def test_a_later_start_only_hosts(self):
        self.run_it(DRIFTWIRE_LABEL='Family photos')
        self.calls.unlink()
        r = self.run_it()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.called(), ['host'])  # a folder taken back later is not shared again

    @unittest.skipIf(os.geteuid() == 0, 'the entrypoint refuses root')
    def test_the_label_is_one_argument(self):
        self.run_it(DRIFTWIRE_LABEL='Family photos')
        self.assertEqual(self.called()[0], f"host share {self.tmp / 'library'} --label Family photos")

    @unittest.skipIf(os.geteuid() == 0, 'the entrypoint refuses root')
    def test_no_library_or_a_refused_share_still_hosts(self):
        r = self.run_it(DRIFTWIRE_LIBRARY=str(self.tmp / 'absent'))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.called(), ['host'])
        self.assertIn('nothing is mounted', r.stdout)
        self.calls.unlink()
        r = self.run_it(SHARE_FAILS='1')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.called()[-1], 'host')
        self.assertIn('could not share', r.stdout)

    @unittest.skipIf(os.geteuid() == 0, 'root may write anywhere')
    def test_a_state_folder_it_cannot_write_stops_it(self):
        (self.tmp / 'state').chmod(0o500)
        self.addCleanup((self.tmp / 'state').chmod, 0o700)
        r = self.run_it()
        self.assertEqual(r.returncode, 1)
        self.assertIn('not writable', r.stderr)
        self.assertEqual(self.called(), [])
        r = self.run_it(XDG_STATE_HOME=str(self.tmp / 'nowhere'))
        self.assertEqual(r.returncode, 1)

    def test_arguments_go_to_the_program(self):
        r = self.run_it('host', 'status', '--watch')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.called(), ['host status --watch'])

    def test_the_scripts_parse(self):
        for name in ('entrypoint.sh', 'build.sh', 'smoke.sh'):
            r = subprocess.run(['sh', '-n', str(DIR / name)], capture_output=True, text=True, check=False)
            self.assertEqual(r.returncode, 0, f'{name}: {r.stderr}')


if __name__ == '__main__':
    unittest.main()
