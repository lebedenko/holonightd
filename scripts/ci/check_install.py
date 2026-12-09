#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Inspect and smoke-test staged executables without touching a live session."""
import argparse
from pathlib import Path
import os
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('stage', type=Path)
parser.add_argument('install_prefix', type=Path)
parser.add_argument('--local', action='store_true')
args = parser.parse_args()
prefix = args.stage / args.install_prefix.relative_to('/')
system_units = prefix / 'lib/systemd/system'
user_units = prefix / ('share/systemd/user' if args.local else 'lib/systemd/user')
suite_units = user_units if args.local else system_units
agent_service = 'holonight-agentd.service'
suite_target = 'holonight-services.target'

agent = user_units / agent_service
assert agent.is_file() and not agent.is_symlink(), agent
assert f'ExecStart={args.install_prefix}/bin/holonight-agentd' in agent.read_text().splitlines(), agent
assert (prefix / 'bin/holonight-agentd').is_file()
assert not (system_units / agent_service).exists()
assert not any(path.is_symlink() for path in args.stage.rglob(agent_service))

for name in ('holonightd.service', 'holonight-healthd.service', suite_target):
    assert (suite_units / name).is_file(), name
suite_members = 'holonight-agentd.service holonight-healthd.service' if args.local else 'holonight-healthd.service'
assert f'Wants={suite_members}' in (suite_units / suite_target).read_text().splitlines()
part_of_suite = f'PartOf={suite_target}'
assert part_of_suite in (suite_units / 'holonight-healthd.service').read_text().splitlines()
assert (part_of_suite in agent.read_text().splitlines()) == args.local

if args.local:
    print('Standalone user unit layout and suite dependencies passed')
    raise SystemExit(0)

for name in ('holonight-healthd', 'holonight-agentd', 'holonight-agent-event', 'hn-agent-run'):
    binary = prefix / 'bin' / name
    assert binary.is_file(), binary
    resolved = subprocess.check_output(['ldd', str(binary)], text=True)
    assert 'not found' not in resolved, resolved
    assert '/work/source' not in resolved, resolved
assert (prefix / 'etc/holonight/holonightd.conf.example').is_file()
with tempfile.TemporaryDirectory() as temporary:
    env = dict(os.environ, HOME=temporary, XDG_STATE_HOME=temporary, XDG_CONFIG_HOME=temporary,
               XDG_RUNTIME_DIR=temporary, DBUS_SESSION_BUS_ADDRESS='unix:path=/nonexistent')
    subprocess.run([prefix / 'bin/holonight-healthd', '--help'], cwd=temporary, env=env, check=True)
    subprocess.run([prefix / 'bin/holonight-agent-event', '--help'], cwd=temporary, env=env, check=True)
    fixture = Path(temporary) / 'fixture.toml'
    fixture.write_text('[general]\ninterval_seconds = 1\nscan_root = "."\ncommands = ["true"]\n')
    subprocess.run([prefix / 'bin/holonight-healthd', '--once', '--config', fixture],
                   cwd=temporary, env=env, check=True, timeout=30)
    # hn-agent-run emits locally with systemd support; invalid arguments exercise parsing only.
    for name in ('holonight-agentd', 'hn-agent-run'):
        result = subprocess.run([prefix / 'bin' / name], cwd=temporary, env=env, capture_output=True, timeout=10)
        assert result.returncode != 0, name
print('Staged payload, dependency resolution and isolated CLI smoke checks passed')
