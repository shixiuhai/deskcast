"""Unit / API tests for deskcast_host (run: pytest -q host/tests)."""
from __future__ import annotations

import asyncio
import json
import os
import platform
import struct

import numpy as np
import pytest
from fastapi.testclient import TestClient
from PIL import Image

from deskcast_host import __version__
from deskcast_host.agent import Agent, DeviceSession
from deskcast_host.dbus_notify import parse_dbus_monitor_block
from deskcast_host.pattern import make_pattern_frame
from deskcast_host.server import create_app
from deskcast_host.sources import (
    PatternSource,
    SourceError,
    WindowSource,
    list_monitors,
)
from deskcast_host.tiles import (
    ALL_TILES,
    COLS,
    H,
    ROWS,
    TILE,
    W,
    build_msg,
    rect_tiles,
    tile_diff,
    to565,
)


def test_version():
    assert __version__


def test_rgb565_colors():
    arr = to565(Image.new("RGB", (W, H), (255, 0, 0)))
    assert arr.shape == (H, W) and arr.dtype == np.uint16
    assert int(arr[0, 0]) == 0xF800
    assert int(to565(Image.new("RGB", (W, H), (255, 255, 255)))[0, 0]) == 0xFFFF
    assert int(to565(Image.new("RGB", (W, H), (0, 255, 0)))[0, 0]) == 0x07E0
    assert int(to565(Image.new("RGB", (W, H), (0, 0, 255)))[0, 0]) == 0x001F


def test_tile_diff_and_rect_tiles():
    a = np.zeros((H, W), dtype=np.uint16)
    b = a.copy()
    b[0:TILE, 0:TILE] = 0xFFFF
    assert tile_diff(a, a) == []
    assert tile_diff(a, b) == [0]
    assert tile_diff(None, a) == ALL_TILES
    # 480x96 toast band = 30 cols x 6 rows = 180 tiles
    band = rect_tiles(0, 0, W, 96)
    assert len(band) == 180 and band == list(range(0, 6 * COLS))
    assert rect_tiles(10, 10, 10, 10) == [0, 1, COLS, COLS + 1]
    assert rect_tiles(-100, -100, W + 200, H + 200) == ALL_TILES


def test_build_msg_roundtrip():
    arr = (np.arange(H * W, dtype=np.uint32) % 65536).astype(np.uint16).reshape(H, W)
    tiles = [0, 599, 17]
    msg = build_msg(arr, tiles, 0x1234)
    assert len(msg) == 8 + len(tiles) * (2 + TILE * TILE * 2)
    typ, fmt, seq, cnt, ts, rsv = struct.unpack_from("<BBHHBB", msg, 0)
    assert (typ, fmt, seq, cnt, ts, rsv) == (1, 0, 0x1234, 3, TILE, 0)
    off = 8
    for idx in tiles:
        (got,) = struct.unpack_from("<H", msg, off)
        off += 2
        assert got == idx
        raw = msg[off:off + TILE * TILE * 2]
        off += TILE * TILE * 2
        row, col = divmod(idx, COLS)
        expect = arr[row * TILE:(row + 1) * TILE, col * TILE:(col + 1) * TILE].astype("<u2").tobytes()
        assert raw == expect


def test_pattern_frame():
    img = make_pattern_frame(0.0, 0)
    assert img.size == (W, H) and img.mode == "RGB"
    src = PatternSource()
    assert src.grab().size == (W, H)
    src.close()


def test_dbus_parser():
    lines = [
        '   string "notify-send"',
        "   uint32 0",
        '   string "dialog-information"',
        '   string "构建完成"',
        '   string "耗时 42s\\n第二行"',
        "   array [",
    ]
    item = parse_dbus_monitor_block(lines)
    assert item == {"app": "notify-send", "title": "构建完成", "body": "耗时 42s\n第二行"}
    assert parse_dbus_monitor_block(['   string "only"']) is None
    assert parse_dbus_monitor_block([]) is None


def test_agent_producer_sources_and_notifications():
    async def run():
        agent = Agent(fps=30)
        agent.start(asyncio.get_running_loop())
        await asyncio.sleep(0.12)
        st = agent.status()
        assert st["source"]["mode"] == "pattern"
        assert agent.preview_jpeg() is not None

        item, delivered = await agent.send_notify("标题", "正文")
        assert delivered == 0
        assert agent.notifications[-1]["title"] == "标题" and item["id"]

        agent.set_source("window", window_id="123", title="Demo")
        st = agent.status()
        assert st["source"]["mode"] == "window" and st["source"]["window"]["id"] == "123"
        agent.set_source("pattern")
        with pytest.raises(ValueError):
            agent.set_source("nope")
        with pytest.raises(ValueError):
            agent.set_source("window")
        agent._producer.cancel()
        try:
            await agent._producer
        except BaseException:
            pass

    asyncio.run(run())


def test_agent_send_notify_with_device():
    async def run():
        agent = Agent(fps=5)
        sent: list[tuple[str, str]] = []

        class FakeWS:
            client = ("127.0.0.1", 1)

            async def send_text(self, s: str) -> None:
                sent.append(("text", s))

            async def send_bytes(self, b: bytes) -> None:
                sent.append(("bin", b.hex()))

            async def close(self) -> None:
                pass

            async def receive(self):
                await asyncio.sleep(3600)

        agent.devices[1] = DeviceSession(ws=FakeWS(), peer="127.0.0.1:1")
        _, delivered = await agent.send_notify("T", "B", "App")
        assert delivered == 1
        texts = [x for k, x in sent if k == "text"]
        assert texts
        frame = json.loads(texts[0])
        assert frame["type"] == "notify" and frame["title"] == "T" and frame["body"] == "B"
        assert frame["app"] == "App"

    asyncio.run(run())


def test_http_api():
    agent = Agent(fps=10)
    app = create_app(agent)
    with TestClient(app) as client:
        r = client.get("/")
        assert r.status_code == 200 and "DeskCast" in r.text
        r = client.get("/api/status")
        assert r.status_code == 200
        assert r.json()["source"]["mode"] == "pattern"

        r = client.post("/api/notify", json={})
        assert r.status_code == 400
        r = client.post("/api/notify", json={"title": "测试", "body": "正文"})
        assert r.status_code == 200 and r.json()["delivered"] == 0
        r = client.get("/api/notifications")
        assert len(r.json()["notifications"]) == 1

        r = client.post("/api/source", json={"mode": "pattern"})
        assert r.status_code == 200
        r = client.post("/api/source", json={"mode": "bogus"})
        assert r.status_code == 400
        r = client.post("/api/source", json={"mode": "window"})
        assert r.status_code == 400

        r = client.post("/api/device/calibrate")
        assert r.status_code == 200 and r.json()["delivered"] == 0
        r = client.post("/api/ota", content=b"")
        assert r.status_code == 400
        r = client.post("/api/ota", content=b"1234")
        assert r.status_code == 400  # no device online

        assert "logs" in client.get("/api/logs").json()
        assert "windows" in client.get("/api/windows").json()


@pytest.mark.skipif(platform.system() == "Windows", reason="Linux/X11 source test")
def test_window_source_missing_window():
    src = WindowSource("999999999", "missing")
    with pytest.raises(SourceError):
        src.grab()
    src.close()


def test_list_monitors_requires_display():
    if os.environ.get("DISPLAY"):
        pytest.skip("DISPLAY is set; capturing test requires a real display")
    with pytest.raises(SourceError):
        list_monitors()
