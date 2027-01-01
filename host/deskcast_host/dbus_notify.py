"""Linux desktop notification listener.

Spawns `dbus-monitor` on the session bus for the
`org.freedesktop.Notifications` `Notify` method call, parses the
app_name / summary / body strings and forwards them to the DeskCast agent.
Enable with `python -m deskcast_host --notify-listen` (best-effort; silently
disabled when dbus-monitor or a session bus is unavailable).
"""
from __future__ import annotations

import asyncio
import re
import shutil
import subprocess
import threading

from deskcast_host.agent import Agent

_STRING_RE = re.compile(r'^\s*string "(.*)"\s*$')


def _unescape_dbus_string(value: str) -> str:
    """Unescape the small subset of escapes dbus-monitor uses in strings."""
    out: list[str] = []
    i = 0
    mapping = {"n": "\n", "t": "\t", "r": "\r", '"': '"', "\\": "\\"}
    while i < len(value):
        ch = value[i]
        if ch == "\\" and i + 1 < len(value):
            out.append(mapping.get(value[i + 1], value[i + 1]))
            i += 2
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def parse_dbus_monitor_block(lines: list[str]) -> dict | None:
    """Extract (app, title, body) from one dbus-monitor Notify block.

    The Notify signature is: app_name (s), replaces_id (u), app_icon (s),
    summary (s), body (s), actions (as), hints (a{sv}), expire_timeout (i).
    The first four `string "..."` values are therefore app_name, app_icon,
    summary and body.
    """
    strings: list[str] = []
    for line in lines:
        m = _STRING_RE.match(line)
        if m:
            strings.append(_unescape_dbus_string(m.group(1)))
            if len(strings) >= 4:
                break
    if len(strings) < 4:
        return None
    app_name, _icon, summary, body = strings[0], strings[1], strings[2], strings[3]
    if not summary.strip() and not body.strip():
        return None
    return {"app": app_name.strip() or "Linux", "title": summary.strip(), "body": body.strip()}


class DbusNotificationListener:
    """Background thread that forwards Linux notifications to the agent."""

    def __init__(self, agent: Agent, loop: asyncio.AbstractEventLoop) -> None:
        self.agent = agent
        self.loop = loop
        self._proc: subprocess.Popen | None = None
        self._thread: threading.Thread | None = None
        self._stopped = False

    def start(self) -> bool:
        if not shutil.which("dbus-monitor"):
            self.agent.log.add("Linux 通知监听跳过：未找到 dbus-monitor")
            return False
        self._thread = threading.Thread(target=self._run, name="dbus-notify", daemon=True)
        self._thread.start()
        self.agent.log.add("Linux 通知监听已启动（dbus-monitor）")
        return True

    def stop(self) -> None:
        self._stopped = True
        if self._proc is not None:
            try:
                self._proc.terminate()
            except Exception:
                pass

    def _emit(self, item: dict) -> None:
        if self._stopped:
            return
        self.agent.log.add(f"系统通知：{item['app']} / {item['title']}")
        fut = asyncio.run_coroutine_threadsafe(
            self.agent.send_notify(
                title=item["title"][:120],
                body=item["body"][:300],
                app=item["app"][:32],
                priority="normal",
                sound="ding",
                ttl=6000,
            ),
            self.loop,
        )
        try:
            fut.result(timeout=2)
        except Exception:
            pass

    def _run(self) -> None:
        # Match by path + member (some clients omit the interface name; the
        # freedesktop spec fixes the object path to /org/freedesktop/Notifications).
        cmd = [
            "dbus-monitor",
            "--session",
            "path='/org/freedesktop/Notifications',member='Notify'",
        ]
        try:
            self._proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1
            )
        except Exception as e:
            self.agent.log.add(f"启动 dbus-monitor 失败：{e}", "error")
            return
        block: list[str] = []
        in_block = False
        try:
            assert self._proc.stdout is not None
            for line in self._proc.stdout:
                if self._stopped:
                    break
                if "member=Notify" in line:
                    in_block = True
                    block = []
                    continue
                if in_block:
                    if line.startswith("method call") or line.startswith("signal "):
                        in_block = False
                        block = []
                        continue
                    block.append(line)
                    # Flush as soon as the first four strings (app, icon,
                    # summary, body) are available; don't wait for the next
                    # D-Bus message (could be a long time).
                    item = parse_dbus_monitor_block(block)
                    if item:
                        self._emit(item)
                        in_block = False
                        block = []
        except Exception as e:
            self.agent.log.add(f"dbus-monitor 读取结束：{e}", "error")
        finally:
            if self._proc is not None:
                try:
                    self._proc.terminate()
                except Exception:
                    pass
