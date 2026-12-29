# Usage Guide: `holonight-agentd` (AI Agent Activity Service)

`holonight-agentd` is a lightweight Linux user daemon that normalizes lifecycle events and notifications across AI coding CLI agents (`Claude Code`, `Codex`, `Kiro CLI`, `Antigravity CLI`), manages dynamic terminal window titles, and integrates with desktop notifications and shell widgets.

---

## 1. Component Overview

Every provider sends desktop notifications with the D-Bus `category` hint `x-holonight.agent.activity`,
including completions and approval requests. HoloNight Shell uses a blue accent for these toasts unless
the notification is critical. Notification servers that ignore the hint can still display and activate them.

| Component | Type | Description |
| :--- | :--- | :--- |
| **`holonight-agentd`** | Daemon | Background service listening on D-Bus (`org.holonight.AgentActivity1`), maintaining session registries, and dispatching desktop notifications (`org.freedesktop.Notifications`). |
| **`holonight-agent-event`** | Ingest CLI | Lightweight event broker invoked by provider hooks (`Claude`, `Codex`, `Kiro`, `Antigravity`). Normalizes JSON hook payloads and publishes events via D-Bus. |
| **`hn-agent-run`** | Launcher CLI | Subprocess wrapper. Dynamically sets terminal title (`Provider · Project`), registers session PID/cwd with `holonight-agentd`, and restores terminal title upon exit. |

---

## 2. Building and Installation

### Local Build & Test
```bash
# Build Debug binary and run unit tests
task configure-tests
task test
```

### Local User Installation (`~/.local`)
```bash
# Build Release binaries and install to ~/.local/bin/ and ~/.local/share/systemd/user/
task install:local
```

### Enabling systemd User Service

The HoloNight source installer places the unit in `/usr/lib/systemd/user/`.
After installation or upgrade, reload your user manager and enable the service
for each account that should run it.

```bash
# Reload user systemd daemon and enable holonight-agentd
systemctl --user daemon-reload
systemctl --user enable --now holonight-agentd.service

# Show the unit and any drop-ins resolved by the user manager
systemctl --user cat holonight-agentd.service

# Check service status
systemctl --user status holonight-agentd.service
```

---

## 3. Dynamic Terminal Titles & Launcher (`hn-agent-run`)

Launch each agent with `hn-agent-run` so its hooks inherit the registered terminal session ID. Click the toast body to focus that terminal, including when it is on another Hyprland workspace. Click × to dismiss while keeping your current focus. Without a registered terminal association, the body also dismisses the toast.

### Basic Usage
```bash
hn-agent-run claude
hn-agent-run codex
hn-agent-run kiro-cli
hn-agent-run agy
```

### Recommended Shell Aliases
Add the following aliases to `~/.zshrc` or `~/.bashrc`:

```bash
alias claude="hn-agent-run claude"
alias codex="hn-agent-run codex"
alias kiro-cli="hn-agent-run kiro-cli"
alias agy="hn-agent-run agy"
```

---

## 4. Agent Lifecycle Hook Configuration

Keep `holonight-agent-event` on the agent's `PATH`. Merge the examples into your existing hook configuration. The event command uses a nonempty `--session-id` first, then the inherited `HOLONIGHT_AGENT_SESSION_ID`, then the ID in the hook payload.

### A. Claude Code

Add the following hooks to `~/.claude/settings.json` to forward completion and attention events.

```json
{
  "hooks": {
    "Notification": [
      {
        "matcher": "permission_prompt|idle_prompt",
        "hooks": [
          {
            "type": "command",
            "command": "holonight-agent-event --provider claude"
          }
        ]
      }
    ],
    "Stop": [
      {
        "matcher": "",
        "hooks": [
          {
            "type": "command",
            "command": "holonight-agent-event --provider claude --event completed"
          }
        ]
      }
    ]
  }
}
```

### B. Kiro CLI

For Kiro CLI V3, create `~/.kiro/hooks/holonight.json`. See the [Kiro hook trigger reference](https://kiro.dev/docs/hooks/types/).

```json
{
  "version": "v1",
  "hooks": [
    {
      "name": "holonight-turn-complete",
      "trigger": "Stop",
      "action": {
        "type": "command",
        "command": "holonight-agent-event --provider kiro --event completed"
      },
      "enabled": true
    }
  ]
}
```

### C. Codex

Merge these commands into `$CODEX_HOME/hooks.json` (default `~/.codex/hooks.json`). Review and trust **both changed commands** with `/hooks` in Codex before using the wrapper. The launcher can check the file and executable but cannot verify trust. See the [Codex hook reference](https://learn.chatgpt.com/docs/hooks).

```json
{
  "hooks": {
    "PermissionRequest": [
      {
        "hooks": [
          {
            "type": "command",
            "command": "if [ \"$HOLONIGHT_CODEX_NOTIFICATIONS\" = 1 ]; then holonight-agent-event --provider codex --event waiting_for_approval || true; fi; echo '{}'"
          }
        ]
      }
    ],
    "Stop": [
      {
        "hooks": [
          {
            "type": "command",
            "command": "if [ \"$HOLONIGHT_CODEX_NOTIFICATIONS\" = 1 ]; then holonight-agent-event --provider codex --event completed || true; fi; echo '{}'"
          }
        ]
      }
    ]
  }
}
```

For interactive Codex with both guarded hooks, an executable event client on PATH and successful registration, `hn-agent-run` sets `HOLONIGHT_CODEX_NOTIFICATIONS=1` and passes `-c tui.notifications=false`. Direct launches, explicit notification overrides and registration failures keep Codex settings. Completion previews include up to 200 characters of the answer in desktop history. Approval previews include only the tool name.

The event client writes diagnostics to stderr and reserves stdout for hook responses. Exit 0 means the daemon accepted the event. Exit 2 means invalid arguments or an unsupported event. Exit 1 indicates unavailable D-Bus support, a missing bus or daemon, timeout, rejection or a malformed reply. Keep the hook response independent of delivery success. Check `systemctl --user status holonight-agentd` and `journalctl --user -u holonight-agentd` for downstream Notify failures. If the daemon fails mid-session, restore it and relaunch the wrapper to renew registration. Native notifications remain disabled for that launch.

### D. Antigravity CLI

Add a hook group to `~/.gemini/config/hooks.json` and use `/hooks` in `agy` to verify it is active. See the [Antigravity hook reference](https://antigravity.google/docs/hooks/).

```json
{
  "holonight": {
    "Stop": [
      {
        "type": "command",
        "command": "holonight-agent-event --provider antigravity --event completed && echo '{\"decision\":\"stop\"}'"
      }
    ]
  }
}
```

---

## 5. D-Bus Interface Reference

- **Service Bus**: User Session Bus (`sd_bus_open_user`)
- **Bus Name**: `org.holonight.AgentActivity1`
- **Object Path**: `/org/holonight/AgentActivity1`
- **Interface**: `org.holonight.AgentActivity1`

### Methods

| Method | Signature | Description |
| :--- | :--- | :--- |
| `RegisterSession` | `(ssuss) -> s` | `(provider, session_id, pid, cwd, metadata_json)` → Returns session ID. |
| `PublishEvent` | `(sssssss) -> b` | `(session_id, provider, cwd, event_type, state_str, title, message)` → Publishes event. |
| `EndSession` | `(ss) -> b` | `(session_id, result_status)` → Terminates active session. |

### Signals Emitted

| Signal | Signature | Description |
| :--- | :--- | :--- |
| `SessionAdded` | `(sss)` | `(session_id, provider, project_path)` |
| `SessionChanged` | `(ssss)` | `(session_id, state_str, title, message)` |
| `SessionRemoved` | `(ss)` | `(session_id, result_status)` |
| `AttentionRequested` | `(ssss)` | `(session_id, provider, title, message)` |

### Real-Time D-Bus Signal Inspection
Monitor D-Bus events using standard CLI tools:

```bash
dbus-monitor --session "type='signal',interface='org.holonight.AgentActivity1'"
```
