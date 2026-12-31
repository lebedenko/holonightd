# Event retention, health reporting and recovery

## Event history

Capacity checks run inside a SQLite write transaction. Live bytes equal
`(page_count - freelist_count) × page_size`. The schema and index roots remain
allocated after the last event is deleted. The store checks that lower bound
before deleting anything and validates the actual measurement during pruning.
It applies the rounded-down 90% target only to exceeded limits. Victims are
ordered by severity, timestamp and ID. Failed measurements, stalled deletion
and failed commits return an error and roll back the transaction. Free pages
remain available for reuse. Physical storage and WAL size can exceed the limit.

Queries require `SQLITE_DONE` before returning events. Export stages complete
JSONL and renames it only after closing the file successfully. An interrupted
query leaves an existing export intact.

## Diagnostics

The memory rule recognizes `oom_killer_invoked`, `memory_pressure_some`,
`memory_pressure_full` and `memory_used_high`. The systemd rule matches
`systemd.unit` and `unit_failed`. Both produce error findings. Failed checks
carry their source, file or rule ID into the report. A confirmed error or
critical finding takes precedence over incomplete coverage.

| Findings | Failed checks | Status | Exit |
| --- | --- | --- | --- |
| None or warnings only | No | OK | 0 |
| None or warnings only | Yes | INCOMPLETE | 1 |
| Error or critical | Either | UNHEALTHY | 1 |

The daemon logs failures and continues. The OOM counter establishes the event.
A nonblocking read of up to 128 records from `/dev/kmsg` supplies optional
victim details. Journal cursors identify distinct scheduled restart records
within the configured window. Every poll reads the window again so repeated
failed-state observations cannot inflate the restart count. D-Bus supplies
the current failed state independently.

## Shutdown and restore

The command runner tracks pipe EOF separately from reaping the shell. Timeout
and cancellation signal the group, allow 250 ms for termination and escalate
to SIGKILL. The runner closes an outstanding pipe and marks discarded output
as truncated. It returns 124 for timeout and 125 for cancellation.

Trash uses a same-mount no-overwrite rename. On `EXDEV`, a private sibling
directory holds the copy until data and staging are synced. Atomic publication
requires `RENAME_NOREPLACE`. Failure before publication preserves the source
and removes staging. After publication the destination parent must sync before
source removal. Cleanup failures identify the completed publication and the
failed step. The [Trash guide](trash/README.md) describes the user contract.

## Measurements and acceptance

Three warm runs of a local C++23 benchmark compiled with GCC `-O2` used
100,000 empty files in 200 directories and 10,000 string-valued observations.
The custom rule matched `^worker-[0-9]+$` against `worker-123`. The built-in
rules ran separately on the same input. Times are wall-clock milliseconds.

| Workload | Before | After |
| --- | ---: | ---: |
| Full traversal | 24.27–24.52 | 24.42–24.60 |
| Built-in rules | 0.30–0.36 | 0.35–0.44 |
| Custom regex | 39.80–41.46 | 4.12–5.01 |

A stop request 10 ms into traversal took another 14.25 ms to return before the
change and 0.0016 ms afterward. The scanner now checks the stop flag per entry.
Regex conditions compile during registration. These measurements describe a
warm local tree and do not bound time spent in an individual filesystem call.

Acceptance covers SQLite commit and query faults, capacity recovery, status
precedence, restart windows, command reaping and cross-mount publication.
Run the opt-in Trash tests in a private mount namespace with disposable
filesystems for the fixture and destination.
