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
import re
import socket
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from dataclasses import dataclass, field
from pathlib import Path

from PIL import Image, ImageOps

from deskcast_host import __version__
from deskcast_host.settings import default_settings_path, load_settings, save_settings
from deskcast_host.sources import PatternSource, RegionSource, WindowSource
from deskcast_host.tiles import MAX_TILES_PER_MSG, TILE, build_msg, pack_tiles, rect_tiles, tile_diff, to565

try:  # Linux 上用于读取内核 TCP 发送队列；其他平台自动降级
    import fcntl
    import struct
    import termios
except ImportError:  # pragma: no cover - Windows/macOS
    fcntl = struct = termios = None

VALID_ROTATIONS = (0, 90, 180, 270)


def _ws_transport(ws):
    """尽力取到 ASGI WebSocket 底层的 asyncio transport（uvicorn websockets 实现）。"""
    try:
        send = getattr(ws, "_send", None)
        for cell in getattr(send, "__closure__", None) or ():
            try:
                obj = cell.cell_contents
            except ValueError:
                continue
            proto = getattr(obj, "__self__", None)
            tr = getattr(proto, "transport", None)
            if tr is not None:
                return tr
    except Exception:
        pass
    return None


def _socket_unsent_bytes(sock) -> int | None:
    """Linux TIOCOUTQ：内核发送队列里尚未交给网卡的字节数（不可用返回 None）。"""
    if sock is None or fcntl is None or termios is None or not hasattr(termios, "TIOCOUTQ"):
        return None
    try:
        packed = fcntl.ioctl(sock.fileno(), termios.TIOCOUTQ, struct.pack("i", 0))
        return int(struct.unpack("i", packed)[0])
    except Exception:
        return None


def _configure_ws_low_latency(ws) -> None:
    """低延迟发送：缩小内核/用户态写缓冲，限制在途帧数，避免旧帧堆积。"""
    tr = _ws_transport(ws)
    if tr is None:
        return
    try:
        # 小写缓冲高/低水位：单帧写满后立即触发 drain 反压，而不是默认 64KB 堆 5~7 帧
        tr.set_write_buffer_limits(high=8192, low=4096)
    except Exception:
        pass
    try:
        sock = tr.get_extra_info("socket")
        if sock is not None:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8192)
            try:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError:
                pass
    except Exception:
        pass


def canvas_size_for_rotation(rotation: int) -> tuple[int, int]:
    """Logical canvas size: landscape 480x320 for 0/180, portrait 320x480 for 90/270."""
    return (320, 480) if int(rotation) in (90, 270) else (480, 320)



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
    reset_sent: bool = False
    tx_seq: int = 0
    backlog: int | None = None


class Agent:
    def __init__(self, fps: int | None = None, port: int = 8098, settings_path: Path | str | None = None) -> None:
        self.listen_port = int(port)
        self.settings_path = Path(settings_path) if settings_path is not None else None
        self._settings = load_settings(self.settings_path)
        self.encoding = str(self._settings.get("encoding") or "auto")
        if self.encoding not in ("auto", "tiles", "jpeg"):
            self.encoding = "auto"
        saved_q = self._settings.get("jpeg_quality")
        if saved_q is None:
            q = 90
        else:
            q = int(saved_q)
            # 兼容旧版配置：v0.4.0 及以前默认 55（切换编码时固定写入），
            # 没有新质量策略标记时自动升级到高画质默认 90。
            if int(self._settings.get("quality_policy") or 1) < 2 and q == 55:
                q = 90
        self.jpeg_quality = max(10, min(90, q))
        if fps is None:
            fps = int(self._settings.get("fps") or 10)
        self.fps = max(1, min(30, int(fps)))
        self._settings["fps"] = self.fps
        self.device_address = str(self._settings.get("device_address") or "")
        rot = int(self._settings.get("rotation") or 0)
        self.rotation = rot if rot in VALID_ROTATIONS else 0
        self.mirror_h = bool(self._settings.get("mirror_h", False))
        self.mirror_v = bool(self._settings.get("mirror_v", False))
        self.canvas_w, self.canvas_h = canvas_size_for_rotation(self.rotation)
        self.log = RingLog()
        self.source_mode = "pattern"
        self.region = {"monitor": 1, "left": 0, "top": 0, "width": 480, "height": 320}
        self.window = {"id": "", "title": ""}
        self.source: object = PatternSource(self.canvas_w, self.canvas_h)
        self.source_error: str | None = None
        self.latest_img: Image.Image | None = None
        self.latest565 = None
        self.latest_rect: tuple[int, int, int, int] | None = None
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
                if self.mirror_h:
                    img = ImageOps.mirror(img)
                if self.mirror_v:
                    img = ImageOps.flip(img)
                arr = to565(img)
                rect = getattr(self.source, "content_rect", None) or (0, 0, self.canvas_w, self.canvas_h)
                try:
                    x, y, rw, rh = (int(v) for v in rect)
                except (TypeError, ValueError):
                    x, y, rw, rh = 0, 0, self.canvas_w, self.canvas_h
                if x < 0 or y < 0 or rw <= 0 or rh <= 0 or x + rw > self.canvas_w or y + rh > self.canvas_h:
                    x, y, rw, rh = 0, 0, self.canvas_w, self.canvas_h
                self.latest_img = img
                self.latest565 = arr
                self.latest_rect = (x, y, rw, rh)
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
        new_fps = max(1, min(30, int(fps)))
        if new_fps != self.fps:
            self.fps = new_fps
            self._settings["fps"] = new_fps
            save_settings(self._settings, self.settings_path)

    def set_encoding(self, mode: str, quality: int | None = None) -> dict:
        """切换编码：auto=小变化走瓦片、大变化自动整帧 JPEG；tiles=只发瓦片（最清晰）；jpeg=强制 JPEG。"""
        if mode not in ("auto", "tiles", "jpeg"):
            raise ValueError("encoding must be 'auto', 'tiles' or 'jpeg'")
        if quality is not None:
            self.jpeg_quality = max(10, min(90, int(quality)))
        self.encoding = mode
        self._settings["encoding"] = mode
        self._settings["jpeg_quality"] = self.jpeg_quality
        self._settings["quality_policy"] = 2
        save_settings(self._settings, self.settings_path)
        self.log.add(f"编码模式 -> {mode}" + (f"（JPEG q{self.jpeg_quality}）" if mode == "jpeg" else ""))
        return self.status()

    def orientation_info(self) -> dict:
        return {
            "rotation": self.rotation,
            "mirror_h": self.mirror_h,
            "mirror_v": self.mirror_v,
            "width": self.canvas_w,
            "height": self.canvas_h,
        }

    async def set_orientation(self, rotation=None, mirror_h=None, mirror_v=None) -> dict:
        """设置屏幕旋转（0/90/180/270）与水平/垂直镜像；设备在线时即时下发并持久化。"""
        if rotation is None:
            new_rot = self.rotation
        else:
            try:
                new_rot = int(rotation)
            except (TypeError, ValueError):
                raise ValueError("rotation 必须是 0、90、180 或 270")
            if new_rot not in VALID_ROTATIONS:
                raise ValueError("rotation 必须是 0、90、180 或 270")
        def as_bool(v, cur):
            if v is None:
                return cur
            if isinstance(v, str):
                return v.strip().lower() in ("1", "true", "yes", "on")
            return bool(v)
        new_mh = as_bool(mirror_h, self.mirror_h)
        new_mv = as_bool(mirror_v, self.mirror_v)
        if (new_rot, new_mh, new_mv) == (self.rotation, self.mirror_h, self.mirror_v):
            return {"ok": True, "orientation": self.orientation_info(), "device_applied": None, "device_error": None}

        # 先把新 rotation 下发给设备（如果在线/配置了地址）；设备离线时只保存主机配置，
        # 等下一次 hello_ack/连接时设备会自动同步。
        device_applied = None
        device_error = None
        if new_rot != self.rotation and (self.devices or self.device_address):
            try:
                base_url, host = self._device_target()
                res = await asyncio.to_thread(
                    self._device_request, base_url, "/config", {"rotation": new_rot}, 2.5
                )
                device_applied = bool(res.get("ok"))
                if not device_applied:
                    device_error = res.get("error") or f"HTTP {res.get('status')}"
            except Exception as e:
                device_applied = False
                device_error = str(e)

        self.rotation = new_rot
        self.mirror_h = new_mh
        self.mirror_v = new_mv
        new_w, new_h = canvas_size_for_rotation(new_rot)
        dims_changed = (new_w, new_h) != (self.canvas_w, self.canvas_h)
        self.canvas_w, self.canvas_h = new_w, new_h
        self._settings["rotation"] = new_rot
        self._settings["mirror_h"] = new_mh
        self._settings["mirror_v"] = new_mv
        save_settings(self._settings, self.settings_path)
        if dims_changed:
            setter = getattr(self.source, "set_canvas", None)
            if setter:
                setter(new_w, new_h)
        self.latest_img = None
        self.latest565 = None
        self.latest_rect = None
        self.frame_id += 1
        for dev in list(self.devices.values()):
            dev.reset_sent = True
            dev.force_tiles.clear()
        mode = "竖屏" if new_w == 320 else "横屏"
        extra = f" · 镜像 H={int(new_mh)} V={int(new_mv)}" if (new_mh or new_mv) else ""
        dev_msg = "" if device_applied is None else (" · 设备已同步" if device_applied else f" · 设备未同步：{device_error}")
        self.log.add(f"屏幕方向 -> {new_rot}° {mode} {new_w}×{new_h}{extra}{dev_msg}")
        return {
            "ok": True,
            "orientation": self.orientation_info(),
            "device_applied": device_applied,
            "device_error": device_error,
        }

    @staticmethod
    def _encode_jpeg(img: Image.Image, quality: int, prefer_bytes: int = 15000,
                     hard_limit: int = 15300) -> bytes | None:
        """整帧 JPEG 编码（画质优先；optimize 生成最优 Huffman 表，同质量体积约小 12–18%）。

        规则：从请求质量（默认 90，质量上限 90）每档降 5，优先选不超过 prefer_bytes
        的最高质量；若都超过 prefer_bytes 但最低到 35 仍 ≤ hard_limit 则用 35 档；
        35 档仍超 hard_limit 才继续降到能装进 WebSocket 单帧（ESP32 库上限 15,360B，
        fmt=1 头部 12B，故 JPEG 硬上限取 15,300B 留出余量），防止整帧发送失败。
        """
        q_hi = max(35, min(90, int(quality)))
        data = None
        for q in range(q_hi, 34, -5):
            buf = io.BytesIO()
            img.save(buf, format="JPEG", quality=q, optimize=True)
            data = buf.getvalue()
            if len(data) <= prefer_bytes:
                return data
        if data is not None and len(data) <= hard_limit:
            return data
        for q in range(30, 4, -5):
            buf = io.BytesIO()
            img.save(buf, format="JPEG", quality=q, optimize=True)
            data = buf.getvalue()
            if len(data) <= hard_limit:
                return data
        return None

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
            self.source = PatternSource(self.canvas_w, self.canvas_h)
            extra = ""
        elif mode == "region":
            for k in ("monitor", "left", "top", "width", "height"):
                if kw.get(k) is not None:
                    self.region[k] = int(kw[k])
            self.region["width"] = max(1, self.region["width"])
            self.region["height"] = max(1, self.region["height"])
            self.source = RegionSource(left=self.region["left"], top=self.region["top"],
                                       width=self.region["width"], height=self.region["height"],
                                       canvas_w=self.canvas_w, canvas_h=self.canvas_h)
            extra = f" {self.region}"
        else:
            wid = str(kw.get("window_id") or "").strip()
            if not wid:
                raise ValueError("window_id required")
            self.window = {"id": wid, "title": str(kw.get("title") or "")}
            self.source = WindowSource(wid, self.window["title"],
                                       canvas_w=self.canvas_w, canvas_h=self.canvas_h)
            extra = f" {self.window}"
        self.source_mode = mode
        self.source_error = None
        # 换源后旧画面与新的帧不再对应，必须重置瓦片基线（否则小差异会残留旧画面）
        for dev in list(self.devices.values()):
            dev.reset_sent = True
            dev.force_tiles.clear()
        self.log.add(f"投屏源切换 -> {mode}{extra}")
        return self.status()

    # ------------------------------------------------------------------ devices
    async def handle_device(self, ws) -> None:
        """Serve one ESP32 WebSocket connection until it disconnects."""
        dev_id = id(ws)
        client = getattr(ws, "client", None)
        peer = f"{client[0]}:{client[1]}" if client else "?"
        dev = DeviceSession(ws=ws, peer=peer)
        _configure_ws_low_latency(ws)
        self.devices[dev_id] = dev
        self.log.add(f"设备已连接 {peer}（在线 {len(self.devices)}）")

        try:
            async with dev.send_lock:
                await ws.send_text(json.dumps({"type": "hello_ack", "proto": 1, "tile": TILE, "fps": self.fps, "rotation": self.rotation}))
        except Exception as e:
            self.log.add(f"hello_ack 发送失败：{e}", "error")

        dev.sender_task = asyncio.create_task(self._send_loop(dev))
        try:
            while True:
                msg = await ws.receive()
                if msg.get("type") == "websocket.disconnect":
                    self.log.add(
                        f"设备关闭连接 {peer}: code={msg.get('code')} reason={msg.get('reason') or '-'}"
                    )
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
                        try:
                            dev.backlog = (dev.tx_seq - int(obj.get("seq", 0))) & 0xFFFF
                        except Exception:
                            dev.backlog = None
                    elif t == "notify_ack":
                        self.log.add(f"通知回执 {peer}: {obj.get('id')} {obj.get('action')}")
                    elif t == "refresh_rect":
                        # Device covered a screen area with a toast; after dismissing it
                        # asks us to resend the tiles under that rectangle.
                        x, y = int(obj.get("x", 0)), int(obj.get("y", 0))
                        w, h = int(obj.get("w", 0)), int(obj.get("h", 0))
                        dev.force_tiles.update(rect_tiles(x, y, w, h, cols=self.canvas_w // TILE, rows=self.canvas_h // TILE))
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

    # 自动模式：一次变化超过多少块瓦片就改用整帧 JPEG（避免慢速 TCP 下从上到下刷屏/幻灯片）
    AUTO_JPEG_TILES = 90
    # 自动模式进入运动期（整帧 JPEG）后的保持时间：期间每帧有变化就继续整帧 JPEG，
    # 不夹杂局部瓦片。否则视频/快速滚动时 JPEG 与瓦片增量交替发送，未变化的瓦片仍停在
    # 上一张 JPEG（压缩残影），变更瓦片又按无损刷新，屏幕上就会出现成片旧画面/条带闪烁。
    AUTO_JPEG_HOLD_S = 1.5
    # 自动模式下，变化瓦片外接矩形面积 ≤ 内容区面积 * 该比例时改发局部矩形 JPEG 补丁，
    # 只重绘变化区域（利用 proto 2 fmt=1），避免为局部变化整屏重刷造成闪烁/掉帧。
    ROI_MAX_AREA_RATIO = 0.6
    # 低延迟发送：每次空闲后只取最新帧，最多一帧在途；上一帧未排空时产生的帧直接丢弃。
    WS_UNSENT_LIMIT = 4096       # 内核发送队列允许残留字节（约 1 个 TCP 窗口的一部分）
    WS_READY_MAX_WAIT_S = 1.0    # 等待排空上限，避免异常连接卡死发送循环

    async def _wait_ws_ready(self, ws) -> None:
        """等待上一帧发出（用户态写缓冲清空且内核发送队列低于阈值），期间新帧只更新 latest。"""
        tr = _ws_transport(ws)
        if tr is None:
            return
        sock = None
        try:
            sock = tr.get_extra_info("socket")
        except Exception:
            pass
        deadline = time.monotonic() + self.WS_READY_MAX_WAIT_S
        while time.monotonic() < deadline:
            try:
                if tr.is_closing():
                    return
                pending = tr.get_write_buffer_size()
            except Exception:
                return
            unsent = _socket_unsent_bytes(sock)
            if pending == 0 and (unsent is None or unsent <= self.WS_UNSENT_LIMIT):
                return
            await asyncio.sleep(0.002)

    @staticmethod
    def _tile_bbox(tiles: list[int], cols: int, rows: int) -> tuple[int, int, int, int] | None:
        """返回变化瓦片的 16px 对齐外接矩形 (x, y, w, h)；空列表返回 None。"""
        if not tiles:
            return None
        min_r = rows
        max_r = -1
        min_c = cols
        max_c = -1
        for idx in tiles:
            r, c = divmod(int(idx), cols)
            if r < 0 or r >= rows or c < 0 or c >= cols:
                continue
            if r < min_r:
                min_r = r
            if r > max_r:
                max_r = r
            if c < min_c:
                min_c = c
            if c > max_c:
                max_c = c
        if max_r < 0:
            return None
        return (min_c * TILE, min_r * TILE, (max_c - min_c + 1) * TILE, (max_r - min_r + 1) * TILE)

    async def _send_loop(self, dev: DeviceSession) -> None:
        """向设备发送画面：auto 小变化发瓦片、大变化发整帧 JPEG；tiles 只发瓦片；jpeg 强制 JPEG。"""
        last_sent = None
        last_fid = -1
        last_enc = ""
        jpeg_hold_until = 0.0
        seq = 0
        stat_t = time.time()
        tiles_s = bytes_s = frames_s = 0
        # 裁边 JPEG（proto 2）：只在有效内容矩形内绘制，跳过黑边像素；
        # 换源/重连/改方向/通知浮层关闭后先发一帧整屏 JPEG 清屏，再切裁边帧。
        need_full_frame = True
        last_rect_sent: tuple[int, int, int, int] | None = None
        rect_logged = False
        roi_logged = False

        def reset_state() -> None:
            nonlocal last_sent, last_fid, jpeg_hold_until, need_full_frame, last_rect_sent, rect_logged, roi_logged
            last_sent = None
            last_fid = -1
            jpeg_hold_until = 0.0
            need_full_frame = True
            last_rect_sent = None
            rect_logged = False
            roi_logged = False
            dev.force_tiles.clear()

        try:
            while True:
                if dev.reset_sent:
                    dev.reset_sent = False
                    reset_state()
                await self._wait_ws_ready(dev.ws)
                fid = self.frame_id
                enc = self.encoding
                if enc != last_enc:
                    last_enc = enc
                    reset_state()
                    self.log.add(f"发送模式 -> {dev.peer}: {enc}")
                force_refresh = bool(dev.force_tiles)
                if (fid != last_fid or force_refresh) and self.latest565 is not None:
                    cur = self.latest565
                    rect = self.latest_rect or (0, 0, self.canvas_w, self.canvas_h)
                    cols = self.canvas_w // TILE
                    rows = self.canvas_h // TILE
                    total = cols * rows
                    now = time.time()
                    use_jpeg = False
                    tiles: list[int] = []
                    initial = last_sent is None
                    if last_rect_sent is not None and rect != last_rect_sent:
                        need_full_frame = True

                    if enc == "jpeg":
                        # 强制 JPEG：只在画面变化（或设备请求补刷）时发送，静止窗口不空转
                        tiles = list(range(total)) if last_sent is None else tile_diff(last_sent, cur)
                        if force_refresh:
                            dev.force_tiles.clear()
                            use_jpeg = True
                        elif tiles:
                            use_jpeg = True
                    elif enc == "tiles":
                        tiles = list(range(total)) if last_sent is None else tile_diff(last_sent, cur)
                        if force_refresh:
                            if last_sent is None:
                                dev.force_tiles.clear()
                            else:
                                tiles = sorted(set(tiles) | dev.force_tiles)
                                dev.force_tiles.clear()
                    else:  # auto
                        tiles = list(range(total)) if initial else tile_diff(last_sent, cur)
                        if now < jpeg_hold_until:
                            # 运动保持期：只发整帧 JPEG；运动持续时续期，静止 1.5 秒后才允许瓦片增量
                            use_jpeg = bool(tiles or force_refresh)
                            if force_refresh:
                                dev.force_tiles.clear()
                            if len(tiles) > self.AUTO_JPEG_TILES:
                                jpeg_hold_until = now + self.AUTO_JPEG_HOLD_S
                        else:
                            if force_refresh:
                                if last_sent is None:
                                    dev.force_tiles.clear()
                                else:
                                    tiles = sorted(set(tiles) | dev.force_tiles)
                                    dev.force_tiles.clear()
                            if len(tiles) > self.AUTO_JPEG_TILES and self.latest_img is not None:
                                use_jpeg = True
                                # 首帧（换源/重连/改方向后）走 JPEG 只是快速铺底，不算运动期，
                                # 这样静态窗口之后的小改动仍可用瓦片 1:1 增量刷新。
                                if not initial:
                                    jpeg_hold_until = now + self.AUTO_JPEG_HOLD_S

                    auto_roi = None
                    if (enc == "auto" and use_jpeg and tiles and not initial
                            and not force_refresh and not need_full_frame
                            and self.latest_img is not None and dev.hello.get("rect")):
                        bbox = self._tile_bbox(tiles, cols, rows)
                        if bbox is not None:
                            content_area = max(1, rect[2] * rect[3])
                            bbox_area = bbox[2] * bbox[3]
                            if bbox_area < content_area and bbox_area <= int(content_area * self.ROI_MAX_AREA_RATIO):
                                auto_roi = bbox

                    if use_jpeg:
                        img = self.latest_img
                        if img is not None:
                            last_fid = fid
                            if force_refresh:
                                need_full_frame = True
                            full = (0, 0, self.canvas_w, self.canvas_h)
                            rect_capable = bool(dev.hello.get("rect"))
                            target = rect
                            use_rect = rect_capable and rect != full and not need_full_frame
                            if not use_rect:
                                target = full
                            if auto_roi is not None:
                                target = auto_roi
                                use_rect = True
                            x, y, rw, rh = target
                            encode_img = img.crop((x, y, x + rw, y + rh)) if use_rect else img
                            jpg = await asyncio.to_thread(self._encode_jpeg, encode_img, self.jpeg_quality)
                            if jpg is None and auto_roi is not None:
                                # 局部补丁编码失败（极少见）→ 回退到内容矩形/整屏帧
                                auto_roi = None
                                target = rect
                                use_rect = rect_capable and rect != full and not need_full_frame
                                if not use_rect:
                                    target = full
                                x, y, rw, rh = target
                                encode_img = img.crop((x, y, x + rw, y + rh)) if use_rect else img
                                jpg = await asyncio.to_thread(self._encode_jpeg, encode_img, self.jpeg_quality)
                            if jpg:
                                if not force_refresh and self.frame_id != fid:
                                    # 编码期间已有更新帧：丢弃本帧，下一轮直接发最新帧
                                    continue
                                seq = (seq + 1) & 0xFFFF
                                if use_rect:
                                    head = bytes((0x03, 1, seq & 0xFF, (seq >> 8) & 0xFF)) + b"".join(
                                        int(v).to_bytes(2, "little") for v in (x, y, rw, rh)
                                    )
                                    if auto_roi is not None:
                                        if not roi_logged:
                                            roi_logged = True
                                            self.log.add(f"局部 JPEG {rw}x{rh}@({x},{y}) -> {dev.peer}")
                                    elif not rect_logged:
                                        rect_logged = True
                                        self.log.add(f"裁边 JPEG {rw}x{rh}@({x},{y}) -> {dev.peer}")
                                else:
                                    head = bytes((0x03, 0, seq & 0xFF, (seq >> 8) & 0xFF))
                                msg = head + jpg
                                async with dev.send_lock:
                                    await dev.ws.send_bytes(msg)
                                dev.tx_seq = seq
                                tiles_s += 1
                                bytes_s += len(msg)
                                frames_s += 1
                                last_rect_sent = rect
                                need_full_frame = False
                            last_sent = cur
                    else:
                        last_fid = fid
                        if tiles:
                            for batch in pack_tiles(tiles, cols=cols, rows=rows):
                                msg = build_msg(cur, batch, seq)
                                seq = (seq + 1) & 0xFFFF
                                async with dev.send_lock:
                                    await dev.ws.send_bytes(msg)
                                dev.tx_seq = seq
                                tiles_s += len(batch)
                                bytes_s += len(msg)
                            frames_s += 1
                            last_rect_sent = rect
                            need_full_frame = False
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
            reason = str(e) or type(e).__name__
            code = getattr(e, "code", None)
            detail = getattr(e, "reason", "")
            if code is not None:
                reason += f" (code={code}" + (f", reason={detail}" if detail else "") + ")"
            self.log.add(f"发送中断 {dev.peer}：{reason}", "error")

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

    # --------------------------------------------------------- device address
    @property
    def config_path(self) -> Path:
        return self.settings_path or default_settings_path()

    @property
    def settings(self) -> dict:
        return {
            "device_address": self.device_address,
            "listen_port": self.listen_port,
            "config_path": str(self.config_path),
            "orientation": self.orientation_info(),
        }

    def _persist_settings(self) -> None:
        self._settings["device_address"] = self.device_address
        save_settings(self._settings, self.settings_path)

    @staticmethod
    def _normalize_device_address(address: str) -> tuple[str, str, int]:
        """Validate user input like `192.168.1.50` or `host:8080` -> base URL, host, port."""
        raw = str(address or "").strip()
        if not raw:
            raise ValueError("address required")
        if "://" not in raw:
            raw = "http://" + raw
        parts = urllib.parse.urlsplit(raw)
        if parts.scheme != "http":
            raise ValueError("仅支持 http 地址（ESP32 设备地址）")
        host = parts.hostname or ""
        if not host or not re.fullmatch(r"[A-Za-z0-9.-]+", host):
            raise ValueError("地址格式不对，示例：192.168.1.50")
        if parts.username or parts.password:
            raise ValueError("地址不要包含用户名/密码")
        if parts.path not in ("", "/") or parts.query or parts.fragment:
            raise ValueError("只填主机名或 IP（可选 :端口），不要带路径")
        port = parts.port or 80
        if not 1 <= port <= 65535:
            raise ValueError("端口超出范围")
        netloc = host if port == 80 else f"{host}:{port}"
        return f"http://{netloc}", host, port

    @staticmethod
    def _local_ip_for(host: str, port: int) -> str:
        """Pick the local interface IP used to reach `host`."""
        try:
            ip = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_DGRAM)[0][4][0]
        except OSError:
            ip = host
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.settimeout(2)
            sock.connect((ip, port))
            return sock.getsockname()[0]
        finally:
            sock.close()

    @staticmethod
    def _post_device_config(base_url: str, host: str, port: int) -> dict:
        """Tell an ESP32 device which host address to connect back to (`POST /config`)."""
        payload = json.dumps({"host": host, "port": port}).encode("utf-8")
        req = urllib.request.Request(
            base_url + "/config",
            data=payload,
            method="POST",
            headers={"Content-Type": "application/json"},
        )
        try:
            with urllib.request.urlopen(req, timeout=5) as resp:
                raw = resp.read().decode("utf-8", "replace")
                try:
                    device = json.loads(raw)
                except ValueError:
                    device = None
                return {"ok": resp.status == 200, "status": resp.status, "response": raw[:200], "device": device}
        except urllib.error.HTTPError as e:
            return {
                "ok": False,
                "status": e.code,
                "response": e.read().decode("utf-8", "replace")[:200],
                "device": None,
            }
        except Exception as e:
            return {"ok": False, "status": 0, "response": str(e)[:200], "device": None}

    async def configure_device(self, address: str) -> dict:
        """把本机地址推给 ESP32（设备 POST /config），成功后保存到 deskcast.json。"""
        base_url, host, port = self._normalize_device_address(address)
        local_ip = await asyncio.to_thread(self._local_ip_for, host, port)
        if local_ip.startswith("127."):
            raise RuntimeError("本机没有到该设备地址的局域网路由，请确认在同一网段")
        self.log.add(f"配置设备 {host}:{port} -> 回连 {local_ip}:{self.listen_port}")
        result = await asyncio.to_thread(self._post_device_config, base_url, local_ip, self.listen_port)
        if not result.get("ok"):
            msg = result.get("response") or "设备没有响应"
            self.log.add(f"设备配置失败 {host}:{port}：{msg}", "error")
            raise RuntimeError(f"无法配置 ESP32 {host}:{port}：{msg}")
        normalized = base_url.removeprefix("http://")
        self.device_address = normalized
        self._persist_settings()
        self.log.add(f"设备已接受配置 {normalized}，等待回连 {local_ip}:{self.listen_port}")
        return {
            "ok": True,
            "address": normalized,
            "host": local_ip,
            "port": self.listen_port,
            "device": result.get("device"),
        }

    # -------------------------------------------------------------- device HTTP
    # 以下为设备 HTTP 辅助：优先用配置的 ESP32 地址，否则用当前在线设备 IP
    def _device_target(self) -> tuple[str, str]:
        """Return (base_url, host) for the configured or currently online device."""
        if self.device_address:
            base_url, host, _port = self._normalize_device_address(self.device_address)
            return base_url, host
        if self.devices:
            dev = next(iter(self.devices.values()))
            ip = dev.hello.get("ip") or dev.peer.split(":")[0]
            if ip:
                return f"http://{ip}", ip
        raise RuntimeError("没有在线设备，且未配置 ESP32 地址")

    @staticmethod
    def _device_request(base_url: str, path: str, payload: dict | None = None,
                        timeout: float = 4.0) -> dict:
        """GET (payload None) or POST JSON to a device HTTP endpoint."""
        data = None
        headers = {}
        if payload is not None:
            data = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(
            base_url + path,
            data=data,
            method="POST" if payload is not None else "GET",
            headers=headers,
        )
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                raw = resp.read().decode("utf-8", "replace")
                try:
                    parsed = json.loads(raw)
                except ValueError:
                    parsed = None
                return {"ok": resp.status == 200, "status": resp.status, "data": parsed}
        except urllib.error.HTTPError as e:
            raw = e.read().decode("utf-8", "replace")[:200]
            return {"ok": False, "status": e.code, "error": raw}
        except Exception as e:
            return {"ok": False, "status": 0, "error": str(e)[:200]}

    async def get_device_info(self) -> dict:
        """Read /config from the device (name, fw, host/port, ip, portal AP name)."""
        base_url, host = self._device_target()
        res = await asyncio.to_thread(self._device_request, base_url, "/config")
        if not res.get("ok") or not isinstance(res.get("data"), dict):
            reason = res.get("error") or f"HTTP {res.get('status')}"
            raise RuntimeError(f"读取设备信息失败（{host}）：{reason}")
        data = res["data"]
        data["address"] = self.device_address or data.get("ip") or host
        return {"ok": True, "device": data}

    async def reboot_device(self) -> dict:
        """POST /reboot to the configured or online device."""
        base_url, host = self._device_target()
        self.log.add(f"重启设备 {host}")
        res = await asyncio.to_thread(self._device_request, base_url, "/reboot", {})
        if not res.get("ok"):
            reason = res.get("error") or f"HTTP {res.get('status')}"
            raise RuntimeError(f"重启设备失败（{host}）：{reason}")
        return {"ok": True, "address": host}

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
                "tx_seq": d.tx_seq,
                "backlog": d.backlog,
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
            "settings": self.settings,
            "encoding": {"mode": self.encoding, "quality": self.jpeg_quality},
            "orientation": self.orientation_info(),
        }

    def preview_jpeg(self, quality: int = 75) -> bytes | None:
        img = self.latest_img
        if img is None:
            return None
        buf = io.BytesIO()
        img.save(buf, format="JPEG", quality=quality)
        return buf.getvalue()
