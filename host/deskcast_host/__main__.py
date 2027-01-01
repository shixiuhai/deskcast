"""CLI entry for DeskCast host (single binary / tray + Web console + CLI notify).

Usage:
    python -m deskcast_host [--host 0.0.0.0] [--port 8098] [--fps 10]
                            [--notify-listen] [--no-tray]
    python -m deskcast_host notify "构建完成" "耗时 42s" [--host 127.0.0.1] [--port 8098]

When a desktop session is available the app shows a tray icon (pystray);
"打开 Web 控制台" opens the embedded Web console in the browser. On headless
machines (or with --no-tray / if the tray backend fails) it runs the same HTTP
server in the foreground — the Web console at http://<host>:8098/ is the
single management interface on every platform.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import threading
import urllib.request
import webbrowser
from pathlib import Path

import uvicorn
from PIL import Image, ImageDraw

from deskcast_host import __version__
from deskcast_host.agent import Agent
from deskcast_host.server import create_app
from deskcast_host.settings import ensure_settings_file

if sys.platform.startswith("linux"):
    # Use the pure-X11 pystray backend; avoids a hard dependency on
    # AppIndicator/Ayatana libraries on minimal Linux desktops.
    os.environ.setdefault("PYSTRAY_BACKEND", "xorg")

try:
    import pystray
except Exception:  # pragma: no cover - optional dependency / headless
    pystray = None


def _notify_cli(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(prog="deskcast-host notify")
    ap.add_argument("title")
    ap.add_argument("body", nargs="?", default="")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8098)
    ap.add_argument("--app", default="DeskCast")
    ap.add_argument("--priority", default="normal", choices=["normal", "high"])
    ap.add_argument("--sound", default="ding", choices=["ding", "alert", "none"])
    ap.add_argument("--ttl", type=int, default=8000)
    args = ap.parse_args(argv)
    payload = json.dumps({
        "title": args.title, "body": args.body, "app": args.app,
        "priority": args.priority, "sound": args.sound, "ttl": args.ttl,
    }, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(
        f"http://{args.host}:{args.port}/api/notify", data=payload,
        headers={"Content-Type": "application/json"}, method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=5) as resp:
            print(resp.read().decode("utf-8"))
    except Exception as e:
        print(f"notify failed: {e}", file=sys.stderr)
        return 1
    return 0


def _tray_image() -> Image.Image:
    """托盘图标：优先使用打包的 assets/deskcast.png，缺失时用代码绘制兜底。"""
    asset = Path(__file__).resolve().parent.parent / "assets" / "deskcast.png"
    try:
        if asset.exists():
            return Image.open(asset).convert("RGBA").resize((64, 64), Image.LANCZOS)
    except Exception:
        pass
    img = Image.new("RGB", (64, 64), (11, 16, 32))
    draw = ImageDraw.Draw(img)
    draw.rounded_rectangle((6, 6, 58, 58), radius=12, fill=(23, 51, 90), outline=(76, 194, 255), width=3)
    draw.rectangle((16, 18, 48, 46), outline=(76, 194, 255), width=2)
    draw.rectangle((20, 22, 32, 30), fill=(76, 194, 255))
    draw.rectangle((36, 34, 44, 42), fill=(255, 150, 40))
    return img


def _tray_available() -> tuple[bool, str]:
    if pystray is None:
        return False, "pystray 不可用"
    if sys.platform.startswith("linux") and not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        return False, "无图形显示（headless）"
    if sys.platform.startswith("linux"):
        try:
            # Validate the X11 display early (raises when DISPLAY is invalid).
            from Xlib import display as _xdisplay  # type: ignore
            _xdisplay.Display()
        except Exception as e:
            return False, f"X11 显示不可用: {e}"
    return True, ""


def _run_with_tray(app, host: str, port: int) -> bool:
    """Start uvicorn in a thread + tray icon in the main thread.

    Returns False if the tray backend fails so the caller can fall back to
    running the server in the foreground.
    """
    config = uvicorn.Config(app, host=host, port=port, log_level="warning", access_log=False)
    server = uvicorn.Server(config)
    thread = threading.Thread(target=server.run, name="deskcast-server", daemon=True)
    thread.start()
    url = f"http://127.0.0.1:{port}/"

    def _quit(icon, _item) -> None:
        server.should_exit = True
        icon.stop()

    icon = pystray.Icon(
        "deskcast",
        _tray_image(),
        "DeskCast",
        menu=pystray.Menu(
            pystray.MenuItem("打开 Web 控制台", lambda _icon, _item: webbrowser.open(url)),
            pystray.MenuItem("退出", _quit),
        ),
    )
    try:
        icon.run()
    except Exception as e:  # tray backend missing / no system tray
        print(f"[deskcast] 托盘不可用，切换为前台服务模式：{e}", flush=True)
        server.should_exit = True
        thread.join(timeout=3)
        try:
            icon.stop()
        except Exception:
            pass
        return False
    thread.join(timeout=5)
    return True


def main(argv: list[str] | None = None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "notify":
        return _notify_cli(argv[1:])

    ap = argparse.ArgumentParser(prog="deskcast-host", description="DeskCast host agent")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8098)
    ap.add_argument("--fps", type=int, default=None, help="frame rate (default: saved config or 10)")
    ap.add_argument("--notify-listen", action="store_true",
                    help="listen to Linux desktop notifications via dbus-monitor")
    ap.add_argument("--no-tray", action="store_true", help="run without the tray icon")
    ap.add_argument("--version", action="version", version=f"deskcast-host {__version__}")
    args = ap.parse_args(argv)

    settings = ensure_settings_file()
    agent = Agent(fps=args.fps if args.fps is not None else settings.get("fps", 10), port=args.port)
    agent.enable_dbus_notify = args.notify_listen
    app = create_app(agent)
    url = f"http://{args.host}:{args.port}/"
    print(f"[deskcast] DeskCast {__version__} | Web console: {url} | device WS: /ws/device", flush=True)
    print(f"[deskcast] config file: {agent.config_path}", flush=True)

    if not args.no_tray:
        ok, reason = _tray_available()
        if ok:
            if _run_with_tray(app, args.host, args.port):
                return 0
        else:
            print(f"[deskcast] 无托盘模式（{reason}），直接前台启动服务", flush=True)

    uvicorn.run(app, host=args.host, port=args.port, log_level="warning", access_log=False)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
