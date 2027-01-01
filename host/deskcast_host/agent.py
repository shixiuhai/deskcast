"""DeskCast host agent core.

Responsibilities (kept independent from FastAPI so it is easy to test):
  * run the frame producer (pattern generator or screen-region capture)
  * accept ESP32 device WebSocket sessions and stream 16x16 tile deltas
  * push notification JSON messages and keep a short history/log buffer
"""
from __future__ import annotations

import asyncio
import io
import json
import time
import urllib.error
import urllib.request
import uuid
from dataclasses import dataclass, field

from PIL import Image

from deskcast_host import __version__
from deskcast_host.sources import PatternSource, RegionSource, WindowSource
from deskcast_host.tiles import ALL_TILES, MAX_TILES_PER_MSG, TILE, build_msg, rect_tiles, tile_diff, to565


class RingLog:
    """Small in-memory log ring shown in the Web console."""

    def __init__(self, limit: int = 300) -> None:
        self.items: list[dict] = []
        self.limit = limit
        self._last_msg = ""
        self._last_ts = 0.0

    def add(self, msg: str, level: str = "info", dedupe_sec: float = 0.0) -> None:
        now = time.time()
        if dedupe_sec and msg == self._last_msg and now - self._last_ts < dedupe_sec:
            return
        item = {"ts": time.strftime("%H:%M:%S", time.localtime(now)), "level": level, "msg": str(msg)}
        self.items.append(item)
        if len(self.items) > self.limit:
            del self.items[: len(self.items) - self.limit]
        self._last_msg = msg
        self._last_ts = now
        print(f"[{item['ts']}] {msg}", flush=True)


@dataclass
class DeviceSession:
    ws: object
    peer: str
    connected_at: float = field(default_factory=time.time)
    hello: dict = field(default_factory=dict)
    last_status: dict = field(default_factory=dict)
    rx_tiles: int = 0
    fps: float = 0.0
    tiles_s: int = 0
    bytes_s: int = 0
    send_lock: asyncio.Lock = field(default_factory=asyncio.Lock)
    sender_task: asyncio.Task | None = None
    force_tiles: set[int] = field(default_factory=set)


class Agent:
    def __init__(self, fps: int = 10) -> None:
        self.fps = max(1, min(30, int(fps)))
        self.log = RingLog()
        self.source_mode = "pattern"
        self.region = {"monitor": 1, "left": 0, "top": 0, "width": 480, "height": 320}
        self.window = {"id": "", "title": ""}
        self.source: object = PatternSource()
        self.source_error: str | None = None
        self.latest_img: Image.Image | None = None
        self.latest565 = None
        self.frame_id = -1
        self.frame_count = 0
        self.devices: dict[int, DeviceSession] = {}
        self.notifications: list[dict] = []
        self.enable_dbus_notify = False
        self._producer: asyncio.Task | None = None

    # ------------------------------------------------------------------ producer
    def start(self, loop: asyncio.AbstractEventLoop) -> None:
        """Start the background frame producer (called once from server startup)."""
        if self._producer is None or self._producer.done():
            self._producer = loop.create_task(self._producer_loop())

    async def _producer_loop(self) -> None:
        while True:
            t0 = time.time()
            try:
                img = self.source.grab()  # type: ignore[attr-defined]
                arr = to565(img)
                self.latest_img = img
                self.latest565 = arr
                self.frame_id += 1
                self.frame_count += 1
                if self.source_error:
                    self.log.add(f"采集已恢复：{self.source_mode}")
                self.source_error = None
            except Exception as e:  # capture errors shouldn't kill the agent
                self.source_error = str(e)
                self.log.add(f"采集失败：{e}", "error", dedupe_sec=5.0)
                await asyncio.sleep(0.5)
            await asyncio.sleep(max(0.0, 1.0 / self.fps - (time.time() - t0)))

    def set_fps(self, fps: int) -> None:
        self.fps = max(1, min(30, int(fps)))

    def set_source(self, mode: str, **kw) -> dict:
        """Switch projection source (`pattern`, `region` or `window`)."""
        if mode not in ("pattern", "region", "window"):
            raise ValueError("mode must be 'pattern', 'region' or 'window'")
        old = self.source
        try:
            old.close()  # type: ignore[attr-defined]
        except Exception:
            pass

        if mode == "pattern":
            self.source = PatternSource()
            extra = ""
        elif mode == "region":
            for k in ("monitor", "left", "top", "width", "height"):
                if kw.get(k) is not None:
                    self.region[k] = int(kw[k])
            self.region["width"] = max(1, self.region["width"])
            self.region["height"] = max(1, self.region["height"])
            self.source = RegionSource(left=self.region["left"], top=self.region["top"],
                                       width=self.region["width"], height=self.region["height"])
            extra = f" {self.region}"
        else:
            wid = str(kw.get("window_id") or "").strip()
            if not wid:
                raise ValueError("window_id required")
            self.window = {"id": wid, "title": str(kw.get("title") or "")}
            self.source = WindowSource(wid, self.window["title"])
            extra = f" {self.window}"
        self.source_mode = mode
        self.source_error = None
        self.log.add(f"投屏源切换 -> {mode}{extra}")
        return self.status()

    # ------------------------------------------------------------------ devices
    async def handle_device(self, ws) -> None:
        """Serve one ESP32 WebSocket connection until it disconnects."""
        dev_id = id(ws)
        client = getattr(ws, "client", None)
        peer = f"{client[0]}:{client[1]}" if client else "?"
        dev = DeviceSession(ws=ws, peer=peer)
        self.devices[dev_id] = dev
        self.log.add(f"设备已连接 {peer}（在线 {len(self.devices)}）")

        try:
            async with dev.send_lock:
                await ws.send_text(json.dumps({"type": "hello_ack", "proto": 1, "tile": TILE, "fps": self.fps}))
        except Exception as e:
            self.log.add(f"hello_ack 发送失败：{e}", "error")

        dev.sender_task = asyncio.create_task(self._send_loop(dev))
        try:
            while True:
                msg = await ws.receive()
                if msg.get("type") == "websocket.disconnect":
                    break
                text = msg.get("text")
                if text is not None:
                    try:
                        obj = json.loads(text)
                    except Exception:
                        obj = {"raw": text}
                    t = obj.get("type") if isinstance(obj, dict) else None
                    if t == "hello":
                        dev.hello = obj
                        self.log.add(f"hello {peer}: fw={obj.get('fw')} ip={obj.get('ip')} heap={obj.get('heap')}")
                        # A reconnecting device may leave an old session behind
                        # (WebSocket close not yet noticed). Drop stale sessions
                        # with the same device IP so the Web console shows one.
                        ip = obj.get("ip")
                        if ip:
                            for other_id, other in list(self.devices.items()):
                                if other is dev or other.hello.get("ip") != ip:
                                    continue
                                self.devices.pop(other_id, None)
                                if other.sender_task is not None:
                                    other.sender_task.cancel()
                                try:
                                    await other.ws.close()
                                except Exception:
                                    pass
                                self.log.add(f"清理旧会话 {other.peer}（同 IP {ip}）")
                    elif t == "status":
                        dev.last_status = obj
                        try:
                            dev.rx_tiles = int(obj.get("rx_tiles", dev.rx_tiles))
                        except Exception:
                            pass
                    elif t == "notify_ack":
                        self.log.add(f"通知回执 {peer}: {obj.get('id')} {obj.get('action')}")
                    elif t == "refresh_rect":
                        # Device covered a screen area with a toast; after dismissing it
                        # asks us to resend the tiles under that rectangle.
                        x, y = int(obj.get("x", 0)), int(obj.get("y", 0))
                        w, h = int(obj.get("w", 0)), int(obj.get("h", 0))
                        dev.force_tiles.update(rect_tiles(x, y, w, h))
                        self.log.add(f"设备请求刷新区域 ({x},{y},{w},{h}) -> {len(dev.force_tiles)} 块")
                    else:
                        self.log.add(f"设备消息 {peer}: {json.dumps(obj, ensure_ascii=False)[:200]}")
        except Exception:
            pass
        finally:
            task = dev.sender_task
            if task is not None:
                task.cancel()
                try:
                    await task
                except BaseException:
                    pass
            self.devices.pop(dev_id, None)
            self.log.add(f"设备断开 {peer}（在线 {len(self.devices)}）")

    async def _send_loop(self, dev: DeviceSession) -> None:
        """Stream keyframe on connect, then only changed 16x16 tiles."""
        last_sent = None
        last_fid = -1
        seq = 0
        stat_t = time.time()
        tiles_s = bytes_s = frames_s = 0
        try:
            while True:
                fid = self.frame_id
                if fid != last_fid and self.latest565 is not None:
                    cur = self.latest565
                    last_fid = fid
                    tiles = ALL_TILES if last_sent is None else tile_diff(last_sent, cur)
                    if dev.force_tiles:
                        if last_sent is None:
                            dev.force_tiles.clear()
                        else:
                            tiles = sorted(set(tiles) | dev.force_tiles)
                            dev.force_tiles.clear()
                    if tiles:
                        for i in range(0, len(tiles), MAX_TILES_PER_MSG):
                            batch = tiles[i:i + MAX_TILES_PER_MSG]
                            msg = build_msg(cur, batch, seq)
                            seq = (seq + 1) & 0xFFFF
                            async with dev.send_lock:
                                await dev.ws.send_bytes(msg)
                            tiles_s += len(batch)
                            bytes_s += len(msg)
                        frames_s += 1
                        if last_sent is None:
                            self.log.add(f"keyframe -> {dev.peer}: {len(tiles)} tiles / {bytes_s} B")
                    last_sent = cur

                now = time.time()
                if now - stat_t >= 1.0:
                    dev.fps = round(frames_s, 1)
                    dev.tiles_s = tiles_s
                    dev.bytes_s = bytes_s
                    tiles_s = bytes_s = frames_s = 0
                    stat_t = now
                await asyncio.sleep(0.01)
        except asyncio.CancelledError:
            raise
        except Exception as e:
            self.log.add(f"发送中断 {dev.peer}：{e}", "error")

    # -------------------------------------------------------------- notifications
    async def send_notify(self, title: str, body: str = "", app: str = "DeskCast",
                          priority: str = "normal", sound: str = "ding", ttl: int = 8000) -> tuple[dict, int]:
        nid = uuid.uuid4().hex[:8]
        item = {
            "id": nid, "app": app, "title": title, "body": body,
            "priority": priority, "sound": sound, "ttl": int(ttl), "ts": time.time(),
        }
        self.notifications.append(item)
        self.notifications = self.notifications[-50:]
        frame = json.dumps({
            "type": "notify", "id": nid, "app": app, "title": title, "body": body,
            "priority": priority, "sound": sound, "ttl": int(ttl),
        }, ensure_ascii=False)
        delivered = 0
        for dev in list(self.devices.values()):
            try:
                async with dev.send_lock:
                    await dev.ws.send_text(frame)
                delivered += 1
            except Exception as e:
                self.log.add(f"通知发送失败 {dev.peer}：{e}", "error")
        self.log.add(f"通知 {nid}：{title!r} -> {delivered} 台设备")
        return item, delivered

    # ----------------------------------------------------------------- commands
    async def send_command(self, name: str) -> int:
        """Send a control command JSON (`{"type":"cmd","name":...}`) to devices."""
        frame = json.dumps({"type": "cmd", "name": name})
        delivered = 0
        for dev in list(self.devices.values()):
            try:
                async with dev.send_lock:
                    await dev.ws.send_text(frame)
                delivered += 1
            except Exception as e:
                self.log.add(f"指令发送失败 {dev.peer}：{e}", "error")
        self.log.add(f"指令 {name} -> {delivered} 台设备")
        return delivered

    # --------------------------------------------------------------------- OTA
    async def flash_firmware(self, data: bytes) -> dict:
        """Upload a firmware image to the first connected device's /ota endpoint."""
        if not data:
            raise ValueError("empty firmware")
        if not self.devices:
            raise RuntimeError("没有在线设备")
        dev = next(iter(self.devices.values()))
        ip = dev.hello.get("ip") or dev.peer.split(":")[0]
        if not ip:
            raise RuntimeError("设备 IP 未知")
        self.log.add(f"开始 OTA：{len(data)} 字节 -> {ip}")
        result = await asyncio.to_thread(self._post_ota, ip, data)
        self.log.add(f"OTA 结果：{result.get('ok')} status={result.get('status')}")
        return result

    @staticmethod
    def _post_ota(ip: str, data: bytes) -> dict:
        boundary = "----DeskCastOTA" + uuid.uuid4().hex
        body = (
            f"--{boundary}\r\n".encode()
            + b'Content-Disposition: form-data; name="firmware"; filename="firmware.bin"\r\n'
            + b"Content-Type: application/octet-stream\r\n\r\n"
            + data
            + f"\r\n--{boundary}--\r\n".encode()
        )
        req = urllib.request.Request(
            f"http://{ip}/ota",
            data=body,
            method="POST",
            headers={"Content-Type": f"multipart/form-data; boundary={boundary}"},
        )
        try:
            with urllib.request.urlopen(req, timeout=60) as resp:
                return {
                    "ok": resp.status == 200,
                    "status": resp.status,
                    "response": resp.read().decode("utf-8", "replace")[:200],
                    "bytes": len(data),
                }
        except urllib.error.HTTPError as e:
            return {
                "ok": False,
                "status": e.code,
                "response": e.read().decode("utf-8", "replace")[:200],
                "bytes": len(data),
            }
        except Exception as e:
            return {"ok": False, "status": 0, "response": str(e)[:200], "bytes": len(data)}

    # ------------------------------------------------------------------- status
    def status(self) -> dict:
        devs = []
        for d in self.devices.values():
            devs.append({
                "peer": d.peer,
                "ip": d.hello.get("ip") or (d.hello.get("ip") if d.hello else None),
                "fw": d.hello.get("fw"),
                "rssi": d.last_status.get("rssi", d.hello.get("rssi")),
                "heap": d.last_status.get("heap", d.hello.get("heap")),
                "rx_tiles": d.last_status.get("rx_tiles", d.rx_tiles),
                "seq": d.last_status.get("seq"),
                "online_s": round(time.time() - d.connected_at, 1),
                "fps": d.fps, "tiles_s": d.tiles_s, "bytes_s": d.bytes_s,
            })
        return {
            "version": __version__,
            "source": {
                "mode": self.source_mode, "region": dict(self.region),
                "window": dict(self.window),
                "fps": self.fps, "error": self.source_error, "frame_id": self.frame_id,
            },
            "devices": devs,
            "notifications": self.notifications[-30:],
        }

    def preview_jpeg(self, quality: int = 75) -> bytes | None:
        img = self.latest_img
        if img is None:
            return None
        buf = io.BytesIO()
        img.save(buf, format="JPEG", quality=quality)
        return buf.getvalue()
