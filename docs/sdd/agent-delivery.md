# Agent delivery and launch identity

The launcher puts a session-specific marker in the terminal title while registering.
It restores the ordinary provider and project title before starting the child. The
daemon reads process ancestry at registration and resolves the canonical provider
and icon for both shell binding and desktop notifications. User icons win over
the installed SVGs and the theme name is the last resort.

The daemon waits up to 500 ms for the optional shell binding. On a new shell bus
owner it resends descriptors asynchronously. Notification actions still carry
the same lineage and initial title. The daemon never receives compositor IDs.

Only a successful registration with the expected session ID, guarded Codex hooks
and a usable event client enables per-launch notification ownership. An explicit
notification override leaves delivery to Codex. Trust is a separate interactive
step. Answer previews go into desktop history. Approval bodies use a validated
tool name and never include tool arguments.

The event client allows 1.5 seconds for publication. Desktop delivery has its own
500 ms budget and journal diagnostics. Acceptance and delivery are distinct.
Run the unit suite and stage a build with systemd enabled, then run
`dbus-run-session -- python3 tests/agent_bus.py STAGED_PREFIX` with dbus-python
and PyGObject. The test uses the documented hooks and disposable services to
verify forwarding, fallback, notification counts, action routing, shell restart,
icon precedence and failure responses.
