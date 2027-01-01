"""Built-in test pattern (clock + pseudo terminal + color bars + moving block).

Used by the `pattern` source so the screen and protocol can be verified
without capturing the desktop.
"""
from __future__ import annotations

import time

from PIL import Image, ImageDraw, ImageFont

from deskcast_host.tiles import W, H, TILE

DEJAVU_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
WQY = "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc"


def _font(path: str, size: int, index: int = 0, fallback=ImageFont.load_default):
    try:
        return ImageFont.truetype(path, size, index=index)
    except Exception:
        return fallback()


F_CLOCK = _font(DEJAVU_BOLD, 54)
F_CN = _font(WQY, 18)
F_CN_S = _font(WQY, 14)
F_MONO = _font(DEJAVU_BOLD, 11)
F_TINY = _font(DEJAVU_BOLD, 10)

LOG_LINES = [
    "$ deskcast --source pattern",
    "[ok] wifi 2.4G connected",
    "[ok] websocket /ws/device",
    "[tx] tile 16x16 rgb565",
    "frame diff -> changed tiles only",
    "static pixels -> zero traffic",
    "image send -> keyframe once",
    "click BOOT -> dismiss (todo)",
    "host: <host-ip>:8098",
    "DeskCast: projection + notify",
]


def make_pattern_frame(t: float, n: int) -> Image.Image:
    """Render one 480x320 test frame; `n` drives motion, `t` drives the clock."""
    img = Image.new("RGB", (W, H), (9, 13, 24))
    d = ImageDraw.Draw(img)

    # Header
    d.rectangle((0, 0, W, 34), fill=(16, 26, 46))
    d.text((14, 7), "DeskCast · 局域网瓦片投影测试", font=F_CN, fill=(150, 205, 255))

    # Big clock
    clock = time.strftime("%H:%M:%S", time.localtime(t))
    d.text((14, 42), clock, font=F_CLOCK, fill=(240, 250, 255))
    d.text((16, 112), time.strftime("%Y-%m-%d  %A", time.localtime(t)), font=F_CN_S, fill=(130, 155, 190))
    d.text((16, 136), "480x320 · SPI 27MHz · tile 16x16 RGB565", font=F_MONO, fill=(100, 130, 165))

    # Pseudo terminal (text updates)
    bx0, by0, bx1, by1 = 292, 42, 468, 200
    d.rounded_rectangle((bx0, by0, bx1, by1), radius=8, fill=(14, 20, 34), outline=(58, 90, 130), width=2)
    d.text((bx0 + 10, by0 + 8), "terminal / updates", font=F_MONO, fill=(110, 220, 160))
    off = (n // 6) % len(LOG_LINES)
    for i in range(7):
        line = LOG_LINES[(off + i) % len(LOG_LINES)]
        color = (200, 210, 225) if i != 2 else (255, 210, 120)
        d.text((bx0 + 10, by0 + 28 + i * 17), line[:24], font=F_MONO, fill=color)

    # 8 color bars
    bars = [
        (255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
        (255, 0, 255), (255, 0, 0), (0, 0, 255), (40, 40, 40),
    ]
    for i, c in enumerate(bars):
        d.rectangle((16 + i * 56, 214, 16 + i * 56 + 54, 258), fill=c)

    # Moving block every frame (exercises small incremental updates)
    span = 448 - 56
    mx = 16 + int((n * 7) % span)
    d.rounded_rectangle((mx, 270, mx + 56, 296), radius=6, fill=(255, 150, 40))
    d.text((16, 276), f"frame {n:06d}  {time.strftime('%H:%M:%S', time.localtime(t))}", font=F_MONO, fill=(190, 205, 225))
    d.text((332, 302), "host <host-ip>:8098 · DeskCast", font=F_TINY, fill=(110, 130, 160))
    return img
