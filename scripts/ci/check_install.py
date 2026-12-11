#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Inspect and smoke-test staged executables without touching a live session."""
import argparse
from pathlib import Path
import os
import subprocess
import tempfile
import tomllib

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
health_service = 'holonight-healthd.service'
suite_target = 'holonight-services.target'

agent = user_units / agent_service
health = suite_units / health_service
for unit, binary_name in ((agent, 'holonight-agentd'), (health, 'holonight-healthd')):
    assert unit.is_file() and not unit.is_symlink(), unit
    binary = prefix / 'bin' / binary_name
    assert binary.is_file() and os.access(binary, os.X_OK), binary
assert f'ExecStart={args.install_prefix}/bin/holonight-agentd' in agent.read_text().splitlines()
health_lines = health.read_text().splitlines()
health_command = f'ExecStart={args.install_prefix}/bin/holonight-healthd'
config_relative = 'share/holonight/healthd.toml'
if args.local:
    assert health_command in health_lines
    assert not any(line.startswith(('StateDirectory=', 'WorkingDirectory=')) for line in health_lines)
    assert not (prefix / config_relative).exists()
else:
    assert f'{health_command} --config "{args.install_prefix}/{config_relative}"' in health_lines
    assert 'StateDirectory=holonight-healthd' in health_lines
    assert 'WorkingDirectory=%S/holonight-healthd' in health_lines
assert not (system_units / agent_service).exists()
assert not any(path.is_symlink() for path in args.stage.rglob(agent_service))

for legacy in args.stage.rglob('holonightd.service'):
    raise AssertionError(f'Obsolete unit in staged install: {legacy}')
suite_members = 'holonight-agentd.service holonight-healthd.service' if args.local else 'holonight-healthd.service'
assert f'Wants={suite_members}' in (suite_units / suite_target).read_text().splitlines()
part_of_suite = f'PartOf={suite_target}'
assert part_of_suite in health.read_text().splitlines()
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
config = prefix / config_relative
settings = tomllib.loads(config.read_text())
assert settings['general'] == {'interval_seconds': 300, 'scan_root': '.', 'commands': []}
assert settings['database']['path'] == 'events.db'
with tempfile.TemporaryDirectory() as temporary:
    env = {key: value for key, value in os.environ.items()
           if key not in ('HOME', 'XDG_CONFIG_HOME', 'XDG_DATA_HOME')}
    subprocess.run([prefix / 'bin/holonight-healthd', '--once', '--config', config],
                   cwd=temporary, env=env, check=True, timeout=30)
    assert (Path(temporary) / 'events.db').is_file()

with tempfile.TemporaryDirectory() as temporary:
    env = dict(os.environ, HOME=temporary, XDG_STATE_HOME=temporary, XDG_CONFIG_HOME=temporary,
               XDG_DATA_HOME=temporary, XDG_RUNTIME_DIR=temporary, DBUS_SESSION_BUS_ADDRESS='unix:path=/nonexistent')
    subprocess.run([prefix / 'bin/holonight-healthd', '--help'], cwd=temporary, env=env, check=True)
    subprocess.run([prefix / 'bin/holonight-agent-event', '--help'], cwd=temporary, env=env, check=True)
    fixture = Path(temporary) / 'fixture.toml'
    custom_database = Path(temporary) / 'custom.db'
    fixture.write_text('[general]\ninterval_seconds = 1\nscan_root = "."\ncommands = ["true"]\n'
                       f'[database]\npath = "{custom_database}"\n')
    subprocess.run([prefix / 'bin/holonight-healthd', '--once', '--config', fixture],
                   cwd=temporary, env=env, check=True, timeout=30)
    assert custom_database.is_file()
    # hn-agent-run emits locally with systemd support; invalid arguments exercise parsing only.
    for name in ('holonight-agentd', 'hn-agent-run'):
        result = subprocess.run([prefix / 'bin' / name], cwd=temporary, env=env, capture_output=True, timeout=10)
        assert result.returncode != 0, name
print('Staged payload, dependency resolution and isolated CLI smoke checks passed')
