# SPDX-License-Identifier: GPL-3.0-or-later
"""Run with dbus-run-session -- python3 tests/agent_bus.py STAGED_PREFIX."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
service = "org.holonight.AgentActivity1"
desktop = "org.freedesktop.Notifications"
shell = "org.holonight.Shell"
interface = shell + ".WindowActivation1"
prefix = Path(sys.argv[1]).resolve()
icons = prefix / "share/holonight/agentd"
client = ["holonight-agent-event", "--provider", "codex"]
launcher = ["hn-agent-run", "codex"]
notices = []
bindings = []
focus = []


class Desktop(dbus.service.Object):
    @dbus.service.method(desktop, in_signature="susssasa{sv}i", out_signature="u")
    def Notify(self, app, old, icon, title, body, actions, hints, timeout):
        notices.append((icon, title, body, actions, hints))
        return len(notices)

    @dbus.service.signal(desktop, signature="us")
    def ActionInvoked(self, number, action):
        pass


class Shell(dbus.service.Object):
    @dbus.service.method(interface, in_signature="sssaus", out_signature="b")
    def BindAgentSession(self, session, provider, icon, lineage, title):
        bindings.append((provider, icon, lineage, title))
        return True

    @dbus.service.method(interface, in_signature="aus", out_signature="b")
    def RequestWindowActivation(self, lineage, title):
        focus.append((lineage, title))
        return True


def pump_until(condition):
    deadline = time.monotonic() + 5
    while not condition():
        assert time.monotonic() < deadline, "D-Bus test timed out"
        GLib.MainContext.default().iteration(False)
        time.sleep(0.003)


def run(args, payload="", status=0):
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as child:
        child.stdin.write(payload)
        child.stdin.close()
        pump_until(lambda: child.poll() is not None)
        error = child.stderr.read()
        assert child.returncode == status, (args, child.returncode, error)
        assert not status or (error and "private" not in error)
        return child.stdout.read()


def test(home):
    os.environ.update(HOME=str(home), CODEX_HOME=str(home),
                      PATH=f"{home}:{prefix}/bin:" + os.environ["PATH"])
    os.environ.pop("HOLONIGHT_CODEX_NOTIFICATIONS", None)
    guide = (Path(__file__).parents[1] / "docs/holonight-agentd-usage.md").read_text()
    hooks = guide.split("### C. Codex")[1].split("```json")[1].split("```")[0]
    (home / "hooks.json").write_text(hooks)
    commands = json.loads(hooks)["hooks"]
    stop, approval = [commands[key][0]["hooks"][0]["command"] for key in ("Stop", "PermissionRequest")]
    fake = home / "codex"
    fake.write_text('#!/bin/sh\necho "flag=$HOLONIGHT_CODEX_NOTIFICATIONS args=$*"\n')
    fake.chmod(0o755)
    assert run(["sh", "-c", stop]) == "{}\n"
    assert "flag= args=prompt" in run(launcher + ["prompt"])
    assert not run(client + ["--event", "completed"], "private", 1)
    assert not run(client + ["--event", "invalid"], status=2)
    assert not run(client, '{"hook_event_name":"Unknown"}', 2)
    notification = Desktop(bus, "/org/freedesktop/Notifications")
    window = Shell(bus, "/org/holonight/Shell")
    bus.request_name(desktop)
    bus.request_name(shell)
    with subprocess.Popen(["holonight-agentd"]) as daemon:
        try:
            pump_until(lambda: bus.name_has_owner(service))
            for args in (["exec"], ["--config=tui.notifications=true"], ["-c", "tui.notifications=false"]):
                assert "flag= args=" + " ".join(args) in run(launcher + args)
            with fake.open("a") as script:
                script.write("echo '{\"last_assistant_message\":\"**done**\"}' | (" + stop + ")\n")
                script.write("echo '{\"tool_name\":\"Bash\"}' | (" + approval + ")\n")
            assert "flag=1 args=-c tui.notifications=false resume --last" in run(launcher + ["resume", "--last"])
            assert len(notices) == 2, notices
            assert all(n[3] == ["default", "Focus terminal"] for n in notices)
            assert notices[0][2] == "done" and notices[0][1].endswith(" — Completed")
            assert notices[1][2] == "Codex needs permission to use Bash."
            assert notices[1][1].endswith(" — Approval required")
            assert bindings[-1][1] == notices[0][0] == str(icons / "codex.svg")
            notification.ActionInvoked(2, "default")
            pump_until(lambda: bool(focus))
            assert focus[-1] == bindings[-1][2:]
            for alias, asset in [("claude", "claude-code"), ("kiro-cli", "kiro"), ("agy", "antigravity")]:
                assert not run(client[:2] + [alias, "--event", "completed"])
                assert notices[-1][0] == str(icons / (asset + ".svg"))
            override = home / ".local/share/icons/holonight/codex.svg"
            override.parent.mkdir(parents=True)
            override.symlink_to(icons / "codex.svg")
            assert not run(client, '{"hook_event_name":"Stop"}')
            assert notices[-1][0] == str(override)
            assert all(n[4].get("category") == "x-holonight.agent.activity" for n in notices), notices
            # A new shell owner receives live sessions without blocking registration.
            proxy = bus.get_object(service, "/org/holonight/AgentActivity1", introspect=False)
            activity = dbus.Interface(proxy, service)
            bus.release_name(shell)
            activity.RegisterSession("codex", "replay", dbus.UInt32(os.getpid()), "/repo", '{}')
            count = len(bindings)
            bus.request_name(shell)
            pump_until(lambda: len(bindings) > count)
            assert bindings[-1][0] == "codex"
            activity.EndSession("replay", "Completed")
            bus.release_name(desktop)
            assert not run(client, '{"hook_event_name":"Stop"}')
        finally:
            daemon.terminate()
    bus.request_name(service)
    # Hold the service name without dispatching a reply.
    with subprocess.Popen(client + ["--event", "completed"], stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as stalled:
        output, error = stalled.communicate(timeout=4)
        assert stalled.returncode == 1 and not output and error
    for signature, value in [("b", False), ("s", "bad")]:
        class Reject(dbus.service.Object):
            @dbus.service.method(service, in_signature="sssssss", out_signature=signature)
            def PublishEvent(self, session, provider, cwd, event, state, title, message):
                return value
        reject = Reject(bus, "/org/holonight/AgentActivity1")
        assert not run(client + ["--event", "completed"], "private", 1)
        reject.remove_from_connection()


with tempfile.TemporaryDirectory() as directory:
    test(Path(directory))
