"""Unit / API tests for deskcast_host (run: pytest -q host/tests)."""
from __future__ import annotations

import asyncio
import io
import json
import time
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
from deskcast_host.settings import ensure_settings_file, load_settings
from deskcast_host.sources import (
    PatternSource,
    SourceError,
    WindowSource,
    fit_rect,
    fit_to_canvas,
    list_monitors,
)
from deskcast_host.tiles import (
    ALL_TILES,
    COLS,
    H,
    MAX_TILES_PER_MSG,
    ROWS,
    TILE,
    W,
    build_msg,
    pack_tiles,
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


def test_pack_tiles_row_runs():
    assert MAX_TILES_PER_MSG == 16
    batches = pack_tiles(ALL_TILES)
    assert sum(len(b) for b in batches) == len(ALL_TILES)
    assert all(1 <= len(b) <= MAX_TILES_PER_MSG for b in batches)
    assert len(batches) == 40  # 20 rows * (16 + 14) tiles
    for b in batches:
        rows = {idx // COLS for idx in b}
        cols = [idx % COLS for idx in b]
        assert len(rows) == 1 and cols == list(range(cols[0], cols[0] + len(cols)))
    # scattered small diff stays in one message
    small = [0, 1, COLS + 5, ROWS * COLS - 1]
    packed = pack_tiles(small)
    assert len(packed) == 1 and packed[0] == small
    assert pack_tiles([]) == []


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


def test_agent_producer_sources_and_notifications(tmp_path):
    async def run():
        agent = Agent(fps=30, settings_path=tmp_path / "deskcast.json")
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


def test_agent_send_notify_with_device(tmp_path):
    async def run():
        agent = Agent(fps=5, settings_path=tmp_path / "deskcast.json")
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


def test_device_address_normalize_and_configure(tmp_path):
    cfg_path = tmp_path / "deskcast.json"
    assert ensure_settings_file(cfg_path) == {"device_address": "", "fps": 10}
    assert cfg_path.exists()
    agent = Agent(fps=5, port=8099, settings_path=cfg_path)
    assert agent.settings["device_address"] == "" and agent.settings["listen_port"] == 8099
    assert agent.settings["config_path"] == str(cfg_path)
    assert Agent._normalize_device_address("192.168.1.50") == ("http://192.168.1.50", "192.168.1.50", 80)
    assert Agent._normalize_device_address("http://host.local:8080/") == ("http://host.local:8080", "host.local", 8080)
    for bad in ("", "ftp://host", "192.168.1.50/x", "user@host", "bad host"):
        with pytest.raises(ValueError):
            Agent._normalize_device_address(bad)

    async def run():
        calls = []
        agent._local_ip_for = lambda host, port: "192.168.1.20"  # type: ignore[method-assign]
        agent._post_device_config = lambda base_url, host, port: (  # type: ignore[method-assign]
            calls.append((base_url, host, port))
            or {"ok": True, "status": 200, "response": "{}", "device": {"ok": True}}
        )
        result = await agent.configure_device("192.168.1.50")
        assert result["ok"] and result["address"] == "192.168.1.50"
        assert result["host"] == "192.168.1.20" and result["port"] == 8099
        assert calls == [("http://192.168.1.50", "192.168.1.20", 8099)]
        assert agent.settings["device_address"] == "192.168.1.50"
        assert load_settings(cfg_path)["device_address"] == "192.168.1.50"
        agent.set_fps(15)
        assert load_settings(cfg_path)["fps"] == 15

    asyncio.run(run())


def test_device_info_and_reboot(tmp_path):
    agent = Agent(fps=5, settings_path=tmp_path / "deskcast.json")
    agent.device_address = "192.168.1.50"
    calls = []

    def fake_request(base_url, path, payload=None, timeout=4.0):
        calls.append((base_url, path, payload))
        if path == "/config":
            return {"ok": True, "status": 200, "data": {"name": "DeskCast", "fw": "v0.3.0",
                                                       "host": "192.168.1.20", "port": 8098,
                                                       "ip": "192.168.1.50", "ap": "DeskCast-1234"}}
        return {"ok": True, "status": 200, "data": {"ok": True}}

    async def run():
        agent._device_request = fake_request  # type: ignore[method-assign]
        info = await agent.get_device_info()
        assert info["ok"] and info["device"]["ap"] == "DeskCast-1234"
        assert info["device"]["address"] == "192.168.1.50"
        rb = await agent.reboot_device()
        assert rb == {"ok": True, "address": "192.168.1.50"}
        assert calls[0] == ("http://192.168.1.50", "/config", None)
        assert calls[1] == ("http://192.168.1.50", "/reboot", {})

    asyncio.run(run())


def test_jpeg_encoding_mode(tmp_path):
    cfg_path = tmp_path / "deskcast.json"
    agent = Agent(fps=5, settings_path=cfg_path)
    assert agent.jpeg_quality == 90
    legacy = tmp_path / "legacy.json"
    legacy.write_text(json.dumps({"jpeg_quality": 55}), encoding="utf-8")
    assert Agent(fps=5, settings_path=legacy).jpeg_quality == 90  # 旧默认 55 自动升级
    img = Image.new("RGB", (W, H), (10, 20, 30))
    data = Agent._encode_jpeg(img, 55)
    assert data is not None and data[:2] == b"\xff\xd8" and len(data) <= 15300
    st = agent.set_encoding("jpeg", 35)
    assert st["encoding"] == {"mode": "jpeg", "quality": 35}
    saved = load_settings(cfg_path)
    assert saved["encoding"] == "jpeg" and saved["jpeg_quality"] == 35
    st = agent.set_encoding("auto", 55)
    assert st["encoding"] == {"mode": "auto", "quality": 55}
    st = agent.set_encoding("tiles")
    assert st["encoding"]["mode"] == "tiles"
    with pytest.raises(ValueError):
        agent.set_encoding("bad")


def test_fit_rect_and_cropped_jpeg_protocol(tmp_path):
    """proto 2 设备：首帧整屏清屏，之后 16:9 内容按 480x270 矩形裁边 JPEG 发送。"""
    assert fit_rect(1920, 1080, 480, 320) == (0, 25, 480, 270)
    assert fit_rect(1080, 1920, 480, 320) == (150, 0, 180, 320)
    assert fit_rect(640, 480, 480, 320) == (26, 0, 427, 320)
    assert fit_rect(480, 320, 480, 320) == (0, 0, 480, 320)

    class FakeWS:
        def __init__(self):
            self.msgs: list[bytes] = []

        async def send_bytes(self, data: bytes) -> None:
            self.msgs.append(bytes(data))

    async def run():
        agent = Agent(fps=30, settings_path=tmp_path / "deskcast.json")
        agent.set_encoding("auto", 55)
        ws = FakeWS()
        dev = DeviceSession(ws=ws, peer="fake")
        dev.hello = {"ip": "192.168.1.50", "rect": 1, "proto": 2, "fw": "v0.3.4"}
        task = asyncio.create_task(agent._send_loop(dev))
        loop = asyncio.get_running_loop()

        async def push(color, timeout: float = 1.0) -> bytes:
            before = len(ws.msgs)
            img = Image.new("RGB", (W, H), color)
            agent.latest_img = img
            agent.latest565 = to565(img)
            agent.latest_rect = (0, 25, 480, 270)
            agent.frame_id += 1
            end = loop.time() + timeout
            while len(ws.msgs) == before:
                assert loop.time() < end, "等待发送超时"
                await asyncio.sleep(0.01)
            return ws.msgs[-1]

        try:
            m0 = await push((20, 20, 20))
            assert m0[0] == 0x03 and m0[1] == 0, "首帧必须整屏 JPEG 清屏"
            m1 = await push((200, 60, 30))
            assert m1[0] == 0x03 and m1[1] == 1, "后续帧走裁边 JPEG fmt=1"
            x, y, w, h = struct.unpack_from("<HHHH", m1, 4)
            assert (x, y, w, h) == (0, 25, 480, 270)
            decoded = Image.open(io.BytesIO(m1[12:]))
            assert decoded.size == (480, 270)
        finally:
            task.cancel()
            with pytest.raises(asyncio.CancelledError):
                await task

    asyncio.run(run())


def test_roi_jpeg_patch_for_localized_change(tmp_path):
    """自动模式局部大变化（>90 块）只发变化区域外接矩形的 fmt=1 JPEG 补丁。"""
    assert Agent._tile_bbox([0], COLS, ROWS) == (0, 0, TILE, TILE)
    assert Agent._tile_bbox([0, 2 * COLS + 3], COLS, ROWS) == (0, 0, 4 * TILE, 3 * TILE)
    assert Agent._tile_bbox([], COLS, ROWS) is None

    class FakeWS:
        def __init__(self):
            self.msgs: list[bytes] = []

        async def send_bytes(self, data: bytes) -> None:
            self.msgs.append(bytes(data))

    async def run():
        agent = Agent(fps=30, settings_path=tmp_path / "deskcast.json")
        agent.set_encoding("auto", 55)
        ws = FakeWS()
        dev = DeviceSession(ws=ws, peer="fake")
        dev.hello = {"ip": "192.168.1.50", "rect": 1, "proto": 2, "fw": "v0.3.5"}
        task = asyncio.create_task(agent._send_loop(dev))
        loop = asyncio.get_running_loop()
        base_arr = np.full((H, W, 3), 20, dtype=np.uint8)

        async def push(arr, timeout: float = 1.0) -> bytes:
            before = len(ws.msgs)
            img = Image.fromarray(arr.copy())
            agent.latest_img = img
            agent.latest565 = to565(img)
            agent.latest_rect = (0, 25, 480, 270)
            agent.frame_id += 1
            end = loop.time() + timeout
            while len(ws.msgs) == before:
                assert loop.time() < end, "等待发送超时"
                await asyncio.sleep(0.01)
            return ws.msgs[-1]

        try:
            m0 = await push(base_arr)
            assert m0[0] == 0x03 and m0[1] == 0  # 首帧整屏清屏
            # 变化 12x10 = 120 块（>90）限定在 x=32..224, y=48..208
            local = base_arr.copy()
            local[48:208, 32:224] = (240, 240, 240)
            m1 = await push(local)
            assert m1[1] == 1
            x, y, w, h = struct.unpack_from("<HHHH", m1, 4)
            assert (x, y, w, h) == (32, 48, 192, 160)
            assert Image.open(io.BytesIO(m1[12:])).size == (192, 160)
            # 全屏变化：回退到内容矩形 480x270
            full = np.full((H, W, 3), 230, dtype=np.uint8)
            m2 = await push(full)
            assert m2[1] == 1
            assert struct.unpack_from("<HHHH", m2, 4) == (0, 25, 480, 270)
            assert Image.open(io.BytesIO(m2[12:])).size == (480, 270)
        finally:
            task.cancel()
            with pytest.raises(asyncio.CancelledError):
                await task

    asyncio.run(run())


def test_latest_frame_only_drops_stale_encoding(tmp_path):
    """编码期间产生新帧时丢弃旧帧，只发送最新帧（低延迟）。"""
    class FakeWS:
        def __init__(self):
            self.msgs: list[bytes] = []

        async def send_bytes(self, data: bytes) -> None:
            self.msgs.append(bytes(data))

    async def run():
        agent = Agent(fps=30, settings_path=tmp_path / "deskcast.json")
        agent.set_encoding("auto", 90)
        ws = FakeWS()
        dev = DeviceSession(ws=ws, peer="fake")
        orig = Agent._encode_jpeg
        calls = {"n": 0}

        def slow_first_encode(img, quality):
            calls["n"] += 1
            if calls["n"] == 1:
                time.sleep(0.08)
            return orig(img, quality, 15000, 15300)

        agent._encode_jpeg = slow_first_encode  # type: ignore[method-assign]
        task = asyncio.create_task(agent._send_loop(dev))
        loop = asyncio.get_running_loop()

        def set_frame(color):
            img = Image.new("RGB", (W, H), color)
            agent.latest_img = img
            agent.latest565 = to565(img)
            agent.latest_rect = (0, 0, W, H)
            agent.frame_id += 1

        try:
            set_frame((10, 20, 30))
            await asyncio.sleep(0.02)  # 第一帧进入慢编码
            set_frame((230, 30, 30))    # 编码期间更新到新帧
            end = loop.time() + 1.5
            while not ws.msgs:
                assert loop.time() < end, "等待发送超时"
                await asyncio.sleep(0.01)
            assert calls["n"] >= 2, "旧帧应被丢弃，重新编码最新帧"
            msg = ws.msgs[0]
            assert msg[0] == 0x03 and msg[1] == 0
            decoded = Image.open(io.BytesIO(msg[4:])).convert("RGB")
            r, g, b = decoded.getpixel((W // 2, H // 2))
            assert r > 150 and g < 100, f"应发送最新红帧，实际像素 {(r, g, b)}"
        finally:
            task.cancel()
            with pytest.raises(asyncio.CancelledError):
                await task

    asyncio.run(run())


def test_auto_mode_holds_jpeg_without_tile_mixing(tmp_path):
    """自动模式运动期保持整帧 JPEG；静止保持期结束后小改动才回到瓦片增量。"""
    class FakeWS:
        def __init__(self):
            self.msgs: list[bytes] = []

        async def send_bytes(self, data: bytes) -> None:
            self.msgs.append(bytes(data))

    def frame_with_tiles(tiles: set[int]) -> Image.Image:
        arr = np.full((H, W, 3), 20, dtype=np.uint8)
        for idx in tiles:
            r, c = divmod(idx, COLS)
            arr[r * TILE:(r + 1) * TILE, c * TILE:(c + 1) * TILE] = 240
        return Image.fromarray(arr)

    async def run():
        agent = Agent(fps=30, settings_path=tmp_path / "deskcast.json")
        agent.set_encoding("auto", 55)
        agent.AUTO_JPEG_HOLD_S = 0.15
        ws = FakeWS()
        dev = DeviceSession(ws=ws, peer="fake")
        task = asyncio.create_task(agent._send_loop(dev))

        async def push(tiles: set[int], timeout: float = 1.0) -> bytes:
            before = len(ws.msgs)
            img = frame_with_tiles(tiles)
            agent.latest_img = img
            agent.latest565 = to565(img)
            agent.frame_id += 1
            loop = asyncio.get_running_loop()
            end = loop.time() + timeout
            while len(ws.msgs) == before:
                assert loop.time() < end, "等待发送超时"
                await asyncio.sleep(0.01)
            return ws.msgs[-1]

        try:
            # 首帧快速铺底：JPEG 但不算运动期
            m0 = await push(set())
            assert m0[0] == 0x03
            # 小改动（静态窗口）：保留瓦片增量
            m1 = await push({0, 1})
            assert m1[0] == 0x01
            # 大变化进入运动期：整帧 JPEG
            m2 = await push(set(range(0, 150)))
            assert m2[0] == 0x03
            # 运动保持期内的小变化仍必须是整帧 JPEG，不能夹杂瓦片条带
            m3 = await push(set(range(0, 150)) | {200, 201})
            assert m3[0] == 0x03
            # 保持期结束且画面静止后，小改动回到瓦片
            await asyncio.sleep(0.2)
            m4 = await push(set(range(0, 150)) | {200, 201, 300})
            assert m4[0] == 0x01
        finally:
            task.cancel()
            with pytest.raises(asyncio.CancelledError):
                await task

    asyncio.run(run())


def test_http_api(tmp_path):
    agent = Agent(fps=10, settings_path=tmp_path / "deskcast.json")
    app = create_app(agent)
    with TestClient(app) as client:
        r = client.get("/")
        assert r.status_code == 200 and "DeskCast" in r.text
        assert "/api-docs" in r.text and "theme-toggle" in r.text and "dev-addr" in r.text
        assert "win-preview" in r.text and "btn-dev-reboot" in r.text
        assert "modal-backdrop" in r.text and "confirmModal(" in r.text
        assert "confirm(" not in r.text  # 弹窗必须用自定义 modal，不用原生 confirm
        assert "btn-touch-cal" not in r.text
        r = client.get("/api-docs")
        assert r.status_code == 200 and "通知推送" in r.text and "/api/notify" in r.text
        r = client.get("/style.css")
        assert r.status_code == 200 and "--bg" in r.text
        r = client.get("/theme.js")
        assert r.status_code == 200 and "deskcast-theme" in r.text
        r = client.get("/favicon.ico")
        assert r.status_code == 200 and r.content[:4] == b"\x00\x00\x01\x00"
        r = client.get("/icon.png")
        assert r.status_code == 200 and r.content[:8] == b"\x89PNG\r\n\x1a\n"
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
        r = client.post("/api/encoding", json={"mode": "bogus"})
        assert r.status_code == 400
        r = client.post("/api/encoding", json={"mode": "jpeg", "quality": 35})
        assert r.status_code == 200 and r.json()["status"]["encoding"]["mode"] == "jpeg"
        r = client.post("/api/encoding", json={"mode": "auto", "quality": 55})
        assert r.status_code == 200 and r.json()["status"]["encoding"]["mode"] == "auto"
        r = client.post("/api/encoding", json={"mode": "tiles"})
        assert r.status_code == 200 and r.json()["status"]["encoding"]["mode"] == "tiles"

        r = client.get("/api/settings")
        assert r.status_code == 200 and "device_address" in r.json() and r.json()["listen_port"] == 8098
        r = client.post("/api/device/connect", json={"address": "ftp://192.168.1.50"})
        assert r.status_code == 400
        r = client.post("/api/device/connect", json={"address": "192.168.1.50/path"})
        assert r.status_code == 400
        r = client.post("/api/device/connect", json={"address": ""})
        assert r.status_code == 400
        assert "ota-drop" not in client.get("/").text  # 固件烧录走脚本，不在 Web 控制台

        assert "logs" in client.get("/api/logs").json()
        assert "windows" in client.get("/api/windows").json()
        r = client.get("/api/device/info")
        assert r.status_code == 502
        r = client.post("/api/device/reboot")
        assert r.status_code == 502
        r = client.get("/api/window/preview", params={"window_id": ""})
        assert r.status_code == 503


def test_portrait_tile_grid_helpers():
    """Portrait 320x480 is a 20x30 tile grid; same 600 tiles but 60 keyframe messages."""
    frame = np.zeros((480, 320), dtype=np.uint16)
    assert len(tile_diff(None, frame)) == 600
    batches = pack_tiles(list(range(600)), cols=20, rows=30)
    assert len(batches) == 60
    assert all(1 <= len(b) <= MAX_TILES_PER_MSG for b in batches)
    for b in batches:
        rows = {i // 20 for i in b}
        cols = [i % 20 for i in b]
        assert len(rows) == 1 and cols == list(range(cols[0], cols[0] + len(cols)))
    assert rect_tiles(0, 0, 320, 96, cols=20, rows=30) == list(range(120))
    msg = build_msg(frame, [0, 599], 7)
    assert len(msg) == 8 + 2 * (2 + TILE * TILE * 2)


def test_orientation_landscape_portrait_mirror_persist(tmp_path):
    settings = tmp_path / "deskcast.json"
    agent = Agent(fps=10, settings_path=settings)
    assert agent.orientation_info() == {
        "rotation": 0, "mirror_h": False, "mirror_v": False, "width": 480, "height": 320,
    }
    res = asyncio.run(agent.set_orientation(rotation=90))
    assert res["ok"] and res["orientation"]["width"] == 320 and res["orientation"]["height"] == 480
    assert agent.source.grab().size == (320, 480)
    res = asyncio.run(agent.set_orientation(mirror_h=True, mirror_v=True))
    assert res["orientation"]["mirror_h"] and res["orientation"]["mirror_v"]
    res = asyncio.run(agent.set_orientation(rotation=180))
    assert res["orientation"]["width"] == 480 and res["orientation"]["height"] == 320
    assert agent.source.grab().size == (480, 320)
    with pytest.raises(ValueError):
        asyncio.run(agent.set_orientation(rotation=45))
    # 持久化：重新加载后沿用方向/镜像设置
    reloaded = Agent(fps=10, settings_path=settings)
    assert reloaded.orientation_info() == {
        "rotation": 180, "mirror_h": True, "mirror_v": True, "width": 480, "height": 320,
    }


def test_http_orientation_api(tmp_path):
    agent = Agent(fps=10, settings_path=tmp_path / "deskcast.json")
    app = create_app(agent)
    with TestClient(app) as client:
        r = client.post("/api/orientation", json={"rotation": 90})
        assert r.status_code == 200 and r.json()["orientation"]["width"] == 320
        st = client.get("/api/status").json()
        assert st["orientation"]["rotation"] == 90 and st["orientation"]["height"] == 480
        r = client.post("/api/orientation", json={"rotation": 270, "mirror_h": True})
        assert r.status_code == 200 and r.json()["orientation"]["rotation"] == 270
        assert r.json()["orientation"]["mirror_h"] is True
        r = client.post("/api/orientation", json={"rotation": 45})
        assert r.status_code == 400
        r = client.post("/api/orientation", json={"rotation": 0, "mirror_h": False, "mirror_v": False})
        assert r.status_code == 200 and r.json()["orientation"]["width"] == 480


def test_web_ui_iteration_markers(tmp_path):
    """v0.3.4 UI iteration: stable window refresh, logs/OTA feedback, pointer region selection."""
    agent = Agent(fps=10, settings_path=tmp_path / "deskcast.json")
    app = create_app(agent)
    with TestClient(app) as client:
        page = client.get("/").text
        for marker in ("win-status", "btn-region-reset", "orientation-group", "mirror-h",
                       "mirror-v", "btn-log-copy", "pointerdown", "setBusy", "document.hidden"):
            assert marker in page
        assert "ota-drop" not in page and "ota-progress" not in page
        api = client.get("/api-docs").text
        assert "table-wrap" in api and "IntersectionObserver" in api
        css = client.get("/style.css").text
        assert ".table-wrap" in css and "touch-action: none" in css and ".seg-buttons" in css


@pytest.mark.skipif(platform.system() == "Windows", reason="Linux/X11 source test")
def test_fit_to_canvas_preserves_aspect_ratio():
    """16:9 / 9:16 / 4:3 sources are letterboxed instead of stretched."""
    landscape = Image.new("RGB", (1920, 1080), (200, 40, 40))
    out = fit_to_canvas(landscape, 480, 320)
    assert out.size == (480, 320)
    assert out.getpixel((240, 0)) == (0, 0, 0)
    assert out.getpixel((240, 24)) == (0, 0, 0)
    assert out.getpixel((240, 25)) == (200, 40, 40)
    assert out.getpixel((240, 294)) == (200, 40, 40)
    assert out.getpixel((240, 295)) == (0, 0, 0)

    portrait = Image.new("RGB", (1080, 1920), (30, 120, 220))
    out = fit_to_canvas(portrait, 480, 320)
    assert out.size == (480, 320)
    assert out.getpixel((149, 160)) == (0, 0, 0)
    assert out.getpixel((150, 160)) == (30, 120, 220)
    assert out.getpixel((329, 160)) == (30, 120, 220)
    assert out.getpixel((330, 160)) == (0, 0, 0)

    four_three = Image.new("RGB", (640, 480), (40, 160, 80))
    out = fit_to_canvas(four_three, 480, 320)
    assert out.size == (480, 320)
    assert out.getpixel((25, 160)) == (0, 0, 0)
    assert out.getpixel((26, 160)) == (40, 160, 80)
    assert out.getpixel((452, 160)) == (40, 160, 80)

    exact = Image.new("RGB", (480, 320), (1, 2, 3))
    assert fit_to_canvas(exact, 480, 320).getpixel((0, 0)) == (1, 2, 3)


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
