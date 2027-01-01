"""FastAPI app for DeskCast: REST API + device WebSocket + Web console."""
from __future__ import annotations

import asyncio
from pathlib import Path

from fastapi import FastAPI, HTTPException, Request, WebSocket
from fastapi.responses import HTMLResponse, JSONResponse, Response

from deskcast_host import __version__
from deskcast_host.agent import Agent
from deskcast_host.dbus_notify import DbusNotificationListener
from deskcast_host.sources import SourceError, list_monitors, list_windows, screenshot_png, window_png

WEB_DIR = Path(__file__).parent / "web"
ASSETS_DIR = Path(__file__).parent.parent / "assets"


def create_app(agent: Agent) -> FastAPI:
    app = FastAPI(title="DeskCast", version=__version__)

    @app.on_event("startup")
    async def _startup() -> None:  # pragma: no cover - framework hook
        loop = asyncio.get_running_loop()
        agent.start(loop)
        if agent.enable_dbus_notify:
            listener = DbusNotificationListener(agent, loop)
            listener.start()

    @app.get("/", response_class=HTMLResponse)
    async def index() -> str:
        return (WEB_DIR / "index.html").read_text(encoding="utf-8")

    @app.get("/api-docs", response_class=HTMLResponse)
    async def api_docs() -> str:
        return (WEB_DIR / "api.html").read_text(encoding="utf-8")

    @app.get("/style.css")
    async def style_css() -> Response:
        return Response((WEB_DIR / "style.css").read_text(encoding="utf-8"), media_type="text/css")

    @app.get("/theme.js")
    async def theme_js() -> Response:
        return Response((WEB_DIR / "theme.js").read_text(encoding="utf-8"), media_type="application/javascript")

    @app.get("/favicon.ico")
    async def favicon() -> Response:
        p = ASSETS_DIR / "deskcast.ico"
        if not p.exists():
            raise HTTPException(status_code=404, detail="icon missing")
        return Response(p.read_bytes(), media_type="image/x-icon",
                        headers={"Cache-Control": "public, max-age=86400"})

    @app.get("/icon.png")
    async def icon_png() -> Response:
        p = ASSETS_DIR / "deskcast.png"
        if not p.exists():
            raise HTTPException(status_code=404, detail="icon missing")
        return Response(p.read_bytes(), media_type="image/png",
                        headers={"Cache-Control": "public, max-age=86400"})

    @app.websocket("/ws/device")
    async def ws_device(ws: WebSocket) -> None:
        await ws.accept()
        await agent.handle_device(ws)

    @app.get("/api/status")
    async def api_status() -> dict:
        return agent.status()

    @app.get("/api/monitors")
    async def api_monitors() -> dict:
        try:
            return {"monitors": list_monitors(), "error": None}
        except SourceError as e:
            return {"monitors": [], "error": str(e)}

    @app.get("/api/windows")
    async def api_windows() -> dict:
        try:
            return {"windows": list_windows(), "error": None}
        except SourceError as e:
            return {"windows": [], "error": str(e)}

    @app.get("/api/screenshot")
    async def api_screenshot(monitor: int = 1, max_width: int = 960) -> Response:
        try:
            png, orig, scaled = screenshot_png(monitor, max_width)
        except SourceError as e:
            return JSONResponse({"error": str(e)}, status_code=503)
        return Response(
            content=png,
            media_type="image/png",
            headers={
                "Cache-Control": "no-store",
                "X-Orig-Width": str(orig[0]),
                "X-Orig-Height": str(orig[1]),
                "X-Scaled-Width": str(scaled[0]),
                "X-Scaled-Height": str(scaled[1]),
            },
        )

    @app.get("/api/window/preview")
    async def api_window_preview(window_id: str = "") -> Response:
        try:
            png, _size = await asyncio.to_thread(window_png, window_id)
        except SourceError as e:
            return JSONResponse({"error": str(e)}, status_code=503)
        return Response(content=png, media_type="image/png", headers={"Cache-Control": "no-store"})

    @app.get("/api/preview")
    async def api_preview() -> Response:
        jpeg = agent.preview_jpeg()
        if jpeg is None:
            raise HTTPException(status_code=404, detail="no frame yet")
        return Response(content=jpeg, media_type="image/jpeg", headers={"Cache-Control": "no-store"})

    @app.post("/api/source")
    async def api_source(request: Request) -> dict:
        data = await request.json()
        mode = data.get("mode")
        if mode not in ("pattern", "region", "window"):
            raise HTTPException(status_code=400, detail="mode must be 'pattern', 'region' or 'window'")
        if data.get("fps") is not None:
            agent.set_fps(int(data["fps"]))
        try:
            status = agent.set_source(
                mode,
                monitor=data.get("monitor"),
                left=data.get("left"),
                top=data.get("top"),
                width=data.get("width"),
                height=data.get("height"),
                window_id=data.get("window_id"),
                title=data.get("title"),
            )
        except (TypeError, ValueError) as e:
            raise HTTPException(status_code=400, detail=str(e))
        return {"ok": True, "status": status}

    @app.post("/api/encoding")
    async def api_encoding(request: Request) -> dict:
        data = await request.json()
        try:
            status = agent.set_encoding(str(data.get("mode") or ""), data.get("quality"))
        except ValueError as e:
            raise HTTPException(status_code=400, detail=str(e))
        return {"ok": True, "status": status}

    @app.post("/api/notify")
    async def api_notify(request: Request) -> dict:
        data = await request.json()
        title = str(data.get("title") or "").strip()
        if not title:
            raise HTTPException(status_code=400, detail="title required")
        item, delivered = await agent.send_notify(
            title=title,
            body=str(data.get("body") or ""),
            app=str(data.get("app") or "DeskCast"),
            priority=str(data.get("priority") or "normal"),
            sound=str(data.get("sound") or "ding"),
            ttl=int(data.get("ttl") or 8000),
        )
        return {"ok": True, "id": item["id"], "delivered": delivered, "notification": item}

    @app.get("/api/settings")
    async def api_settings() -> dict:
        return agent.settings

    @app.post("/api/device/connect")
    async def api_device_connect(request: Request) -> dict:
        """Push this host's WebSocket address to an ESP32 at the given IP/hostname."""
        data = await request.json()
        try:
            return await agent.configure_device(str(data.get("address") or ""))
        except ValueError as e:
            raise HTTPException(status_code=400, detail=str(e))
        except RuntimeError as e:
            raise HTTPException(status_code=502, detail=str(e))

    @app.get("/api/device/info")
    async def api_device_info() -> dict:
        """Read device configuration/status via device HTTP GET /config."""
        try:
            return await agent.get_device_info()
        except RuntimeError as e:
            raise HTTPException(status_code=502, detail=str(e))

    @app.post("/api/device/reboot")
    async def api_device_reboot() -> dict:
        """Ask the device to reboot (POST /reboot on device HTTP)."""
        try:
            return await agent.reboot_device()
        except RuntimeError as e:
            raise HTTPException(status_code=502, detail=str(e))

    @app.post("/api/ota")
    async def api_ota(request: Request) -> dict:
        """Upload a firmware image (raw body) and forward it to the device /ota."""
        data = await request.body()
        if not data:
            raise HTTPException(status_code=400, detail="empty firmware")
        if len(data) > 3 * 1024 * 1024:
            raise HTTPException(status_code=413, detail="firmware too large")
        try:
            result = await agent.flash_firmware(data)
        except (RuntimeError, ValueError) as e:
            raise HTTPException(status_code=400, detail=str(e))
        return {"ok": bool(result.get("ok")), **result}

    @app.get("/api/notifications")
    async def api_notifications() -> dict:
        return {"notifications": agent.notifications[-50:]}

    @app.get("/api/logs")
    async def api_logs() -> dict:
        return {"logs": agent.log.items[-200:]}

    return app
