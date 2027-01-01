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

from PIL import Image

from deskcast_host import __version__
from deskcast_host.settings import default_settings_path, load_settings, save_settings
from deskcast_host.sources import PatternSource, RegionSource, WindowSource
from deskcast_host.tiles import ALL_TILES, MAX_TILES_PER_MSG, TILE, build_msg, pack_tiles, rect_tiles, tile_diff, to565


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
    def __init__(self, fps: int | None = None, port: int = 8098, settings_path: Path | str | None = None) -> None:
        self.listen_port = int(port)
        self.settings_path = Path(settings_path) if settings_path is not None else None
        self._settings = load_settings(self.settings_path)
        self.encoding = str(self._settings.get("encoding") or "auto")
        if self.encoding not in ("auto", "tiles", "jpeg"):
            self.encoding = "auto"
        self.jpeg_quality = max(10, min(90, int(self._settings.get("jpeg_quality") or 55)))
        if fps is None:
            fps = int(self._settings.get("fps") or 10)
        self.fps = max(1, min(30, int(fps)))
        self._settings["fps"] = self.fps
        self.device_address = str(self._settings.get("device_address") or "")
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
            self.jpeg_quality = max(10, min(85, int(quality)))
        self.encoding = mode
        self._settings["encoding"] = mode
        self._settings["jpeg_quality"] = self.jpeg_quality
        save_settings(self._settings, self.settings_path)
        self.log.add(f"编码模式 -> {mode}" + (f"（JPEG q{self.jpeg_quality}）" if mode == "jpeg" else ""))
        return self.status()

    @staticmethod
    def _encode_jpeg(img: Image.Image, quality: int, prefer_bytes: int = 10000,
                     hard_limit: int = 14800) -> bytes | None:
        """整帧 JPEG 编码（质量优先）。

        规则：从请求质量（默认 45）每档降 5，优先压到 prefer_bytes(≤10KB) 以内；
        质量不低于 25（3.5 寸屏观感足够）；若 25 档仍大于 prefer_bytes 但不超过
        WebSocket 单帧 hard_limit(14.8KB) 就直接用 25 档，不再继续降质量；
        只有 25 档超过 14.8KB（极少数高噪画面）才继续降到能装进单帧。
        """
        q_hi = max(25, min(90, int(quality)))
        data = None
        for q in range(q_hi, 24, -5):
            buf = io.BytesIO()
            img.save(buf, format="JPEG", quality=q)
            data = buf.getvalue()
            if len(data) <= prefer_bytes:
                return data
        if data is not None and len(data) <= hard_limit:
            return data
        for q in range(20, 4, -5):
            buf = io.BytesIO()
            img.save(buf, format="JPEG", quality=q)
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

    # 自动模式：一次变化超过多少块瓦片就改用整帧 JPEG（避免慢速 TCP 下从上到下刷屏/幻灯片）
    AUTO_JPEG_TILES = 90

    async def _send_loop(self, dev: DeviceSession) -> None:
        """向设备发送画面：auto 小变化发瓦片、大变化发整帧 JPEG；tiles 只发瓦片；jpeg 强制 JPEG。"""
        last_sent = None
        last_fid = -1
        last_enc = ""
        seq = 0
        stat_t = time.time()
        tiles_s = bytes_s = frames_s = 0
        try:
            while True:
                fid = self.frame_id
                enc = self.encoding
                if enc != last_enc:
                    last_enc = enc
                    last_sent = None
                    dev.force_tiles.clear()
                    self.log.add(f"发送模式 -> {dev.peer}: {enc}")
                if fid != last_fid and self.latest565 is not None:
                    cur = self.latest565
                    use_jpeg = (enc == "jpeg")
                    tiles: list[int] = []
                    if enc != "jpeg":
                        tiles = ALL_TILES if last_sent is None else tile_diff(last_sent, cur)
                        if dev.force_tiles:
                            if last_sent is None:
                                dev.force_tiles.clear()
                            else:
                                tiles = sorted(set(tiles) | dev.force_tiles)
                                dev.force_tiles.clear()
                        if enc == "auto" and len(tiles) > self.AUTO_JPEG_TILES and self.latest_img is not None:
                            use_jpeg = True
                    if use_jpeg:
                        img = self.latest_img
                        if img is not None:
                            last_fid = fid
                            jpg = await asyncio.to_thread(self._encode_jpeg, img, self.jpeg_quality)
                            if jpg:
                                seq = (seq + 1) & 0xFFFF
                                msg = bytes((0x03, 0, seq & 0xFF, (seq >> 8) & 0xFF)) + jpg
                                async with dev.send_lock:
                                    await dev.ws.send_bytes(msg)
                                tiles_s += 1
                                bytes_s += len(msg)
                                frames_s += 1
                                last_sent = cur
                    else:
                        last_fid = fid
                        if tiles:
                            for batch in pack_tiles(tiles):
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
            reason = str(e) or type(e).__name__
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

    # --------------------------------------------------------------------- OTA
    async def flash_firmware(self, data: bytes) -> dict:
        """Upload a firmware image to the first connected device's /ota endpoint."""
        if not data:
            raise ValueError("empty firmware")
        if self.devices:
            dev = next(iter(self.devices.values()))
            ip = dev.hello.get("ip") or dev.peer.split(":")[0]
        elif self.device_address:
            ip = urllib.parse.urlsplit("http://" + self.device_address).hostname or ""
        else:
            raise RuntimeError("没有在线设备，也还没有配置 ESP32 地址")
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
            "settings": self.settings,
            "encoding": {"mode": self.encoding, "quality": self.jpeg_quality},
        }

    def preview_jpeg(self, quality: int = 75) -> bytes | None:
        img = self.latest_img
        if img is None:
            return None
        buf = io.BytesIO()
        img.save(buf, format="JPEG", quality=quality)
        return buf.getvalue()
