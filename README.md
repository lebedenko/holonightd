# holonightd

For current build, test, container acceptance and provider workflows, see [DEVELOPMENT.md](DEVELOPMENT.md).

`holonightd` is a C++23 Linux daemon workspace with two focused services:

- `holonight-healthd` collects system health observations, persists them in SQLite, evaluates diagnostic rules, and runs configured maintenance checks.
- `holonight-agentd` tracks AI coding-agent sessions over the user D-Bus and forwards desktop notifications.

There is no GUI stack and no Qt/QML dependency.

## Build

```sh
task build
```

## Run

```sh
task run
```

Without `--once`, the daemon loops until it receives `SIGINT` or `SIGTERM`.

### System service

The system unit installed under `/usr` reads `/usr/share/holonight/healthd.toml` and
works in `/var/lib/holonight-healthd`. Every 300 seconds it scans that directory,
records observations in `events.db`, and runs no shell commands.

Storage pressure diagnostics identify the mount, block or inode usage percentage,
and available bytes or free inodes. The default thresholds are 85% for warnings
and 95% for critical observations. Pacman database locks are reported as stale
only after five minutes and a complete Linux process descriptor scan that finds
no open handle to the same file.

To use an administrator-owned configuration, copy the packaged TOML to
`/etc/holonight/healthd.toml` and set `[database]` `path` explicitly, for example
`path = "/var/lib/holonight-healthd/events.db"`. Use
`sudo systemctl edit holonight-healthd.service` to add a drop-in:

```ini
[Service]
ExecStart=
ExecStart=/usr/bin/holonight-healthd --config /etc/holonight/healthd.toml
```

Review any existing drop-ins before editing, then restart the service to apply the
configuration. Package upgrades preserve drop-ins and leave existing databases in place.
To continue using an existing database, specify its absolute path in the custom TOML.

## Test, Format, Lint

```sh
task test
task format-check
task tidy
```

Apply formatting in-place:

```sh
task format
```

## Current Structure

- `apps/healthd`: health daemon CLI and signal handling.
- `apps/agentd`: agent-activity D-Bus service.
- `apps/agent-event`: provider-hook event ingestion CLI.
- `apps/agent-run`: supervised agent launcher and terminal-title wrapper.
- `include/holonightd`: public component APIs.
- `libs/config`, `libs/logging`, `libs/process`: shared infrastructure.
- `libs/storage`: normalized observation schema and thread-safe SQLite event store.
- `libs/health`: collectors, diagnostic rules, daemon orchestration, and local summaries.
- `libs/agent`: agent-event normalization, session registry, and desktop notifications.
- `tests/`: unit tests using Google Test (GTest).

## Configuration

By default the daemon reads its config from:

```
$XDG_CONFIG_HOME/holonight/holonightd.toml
```

If `XDG_CONFIG_HOME` is unset or empty, it falls back to `~/.config/holonight/holonightd.toml`.

Pass `--config PATH` to override the resolved path entirely.

Config is TOML with a `[general]` section and optional `[storage]`, `[memory]`, and `[database]` sections:

```toml
[general]
interval_seconds = 300
scan_root = "."
log_level = "info"  # "debug", "info", "warn", "error"
commands = [
    "cmake --build build",
    "ctest --test-dir build/dev --output-on-failure",
]

[storage]
warning_threshold = 85.0
critical_threshold = 95.0
# mount_points = ["/", "/home"]

[memory]
some_warning_threshold = 10.0
full_critical_threshold = 25.0
meminfo_warning_threshold = 85.0

[database]
# path = "/custom/path/events.db"  # Defaults to $XDG_DATA_HOME/holonight/events.db or ~/.local/share/holonight/events.db
retention_days = 30                # Default: 30 days
max_bytes = 52428800               # Default: 50 MB (52,428,800 bytes)
max_events = 100000                # Default: 100,000 events
```

`commands` is optional and defaults to an empty list. Each command is limited to 60 seconds and 1 MiB of combined output; shutdown requests cancel a running command. `interval_seconds` and `scan_root` are required. Storage and memory percentages must be between 0 and 100, and the storage warning threshold cannot exceed its critical threshold. `[database]` configures the SQLite `EventStore` path, age retention period, and capacity limits (`max_bytes`, `max_events`). A missing or malformed config file is a hard error.

See [docs/holonight-agentd-usage.md](docs/holonight-agentd-usage.md) for agent-service installation, hook configuration, and D-Bus usage.

### Event retention and exports

The byte limit measures live SQLite pages, including schema and indexes. SQLite can
reuse free pages, so the database file and its write-ahead log can exceed `max_bytes`.
When a limit is exceeded, the daemon prunes to 90% of that limit, starting with
the lowest severity and oldest events. An impossible target or failed measurement
rolls back capacity pruning. JSONL exports replace the destination only after a
complete query and a successful write.

### Health reports and shutdown

Run `holonight-healthd --status` for a single report. `UNHEALTHY` means at least
one error or critical finding. Otherwise, a failed check produces `INCOMPLETE`.
Both return exit code 1. `OK` returns 0 and can include warnings. Reports list
failed checks alongside successful findings. Periodic runs log failures and continue.

Systemd flapping counts scheduled restart jobs in the configured journal window.
Failed units come from D-Bus. Memory checks use PSI or meminfo and the vmstat OOM
counter. Victim details may be unknown when the kernel log is unavailable.

On timeout or cancellation, the daemon sends SIGTERM to the command group and
allows 250 ms before escalating to SIGKILL. Exit codes are 124 and 125 respectively.
Discarded output is marked as truncated.

## Trash retention

The daily `holonight-trash-cleanup.timer` user unit runs retention independently
of the desktop apps. Retention starts disabled and reads the shared Settings
policy. See [Trash provider and retention](docs/sdd/trash/README.md) for the policy
format, mount eligibility and timer activation.

## Logging & Level Precedence

`holonightd` logs natively to **systemd journal** (`sd_journal_send`) with structured syslog metadata (`MESSAGE`, `PRIORITY`, `SYSLOG_IDENTIFIER=holonightd`).

Log levels are resolved in strict order of precedence:
1. `--debug` / `-d` CLI flag (forces `DEBUG` level and redirects output to `stdout`)
2. `HOLONIGHTD_LOG_LEVEL` environment variable (`debug`, `info`, `warn`, `error`)
3. `log_level` setting in `holonightd.toml`
4. Build-type default (`DEBUG` for Debug builds, `INFO` for Release builds)

Passing `--debug` or `-d` forces log level to `debug` and redirects log output from systemd journal to standard output (`stdout`) formatted as `YYYY-MM-DDTHH:MM:SS%z LEVEL message`.

## Rehearse push CI locally

See [DEVELOPMENT.md](DEVELOPMENT.md) for current native and container commands.

The snapshot includes current tracked files and non-ignored new files, omits deleted
files and ignored outputs, and reports new inputs to add before pushing. Host inputs
are mounted read-only; each lane copies them into a disposable writable container
filesystem. Existing development builds are untouched. Application build artifacts
are never reused; container layers may be cached. The launcher explicitly pulls pinned
images before running containers with `--pull=never --network=none`. The release build gate
uses the same Release acceptance lane. Project-specific mutable images are retired.

See [DEVELOPMENT.md](DEVELOPMENT.md) for current native and container commands.

Run launcher regressions with `python3 scripts/ci/test_launcher.py`.

## Installed dependencies

See [DEVELOPMENT.md](DEVELOPMENT.md) for current native and container commands.
