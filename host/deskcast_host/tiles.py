"""Tile protocol helpers shared by the host agent.

Wire format (see docs/requirements.md §P-03):

    u8  type = 0x01        (tile frame)
    u8  fmt  = 0           (0 = RGB565, 2 bytes/pixel)
    u16 seq                (little-endian, wraps at 65535)
    u16 count              (number of tiles in this message)
    u8  tile_size = 16
    u8  reserved = 0

    followed by `count` records:
        u16 tile_index     (row * COLS + col)
        u8[16*16*2] RGB565 (little-endian)

A full 480x320 frame is 30x20 = 600 tiles; the sender batches at most 8
tiles per WebSocket message (<= ~4.1 KB) to keep ESP32 heap usage bounded.
"""
from __future__ import annotations

import struct

import numpy as np
from PIL import Image

W, H, TILE = 480, 320, 16
COLS, ROWS = W // TILE, H // TILE
ALL_TILES = list(range(COLS * ROWS))
MAX_TILES_PER_MSG = 8


def to565(img: Image.Image) -> np.ndarray:
    """Convert a PIL RGB image (480x320) into a uint16 RGB565 array."""
    a = np.asarray(img.convert("RGB"), dtype=np.uint16)
    r, g, b = a[..., 0], a[..., 1], a[..., 2]
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def tile_diff(prev: np.ndarray | None, cur: np.ndarray) -> list[int]:
    """Return indices of 16x16 tiles that changed between two frames.

    `prev is None` means "no previous frame" -> request a full keyframe.
    """
    if prev is None:
        return ALL_TILES
    diff = prev != cur
    tile_changed = diff.reshape(ROWS, TILE, COLS, TILE).any(axis=(1, 3))
    return np.flatnonzero(tile_changed.ravel()).tolist()


def rect_tiles(x: int, y: int, w: int, h: int) -> list[int]:
    """Return tile indices intersecting the given pixel rectangle."""
    x0 = max(0, int(x) // TILE)
    y0 = max(0, int(y) // TILE)
    x1 = min(COLS, (int(x) + int(w) + TILE - 1) // TILE)
    y1 = min(ROWS, (int(y) + int(h) + TILE - 1) // TILE)
    return [r * COLS + c for r in range(y0, y1) for c in range(x0, x1)]


def build_msg(frame565: np.ndarray, tiles: list[int], seq: int) -> bytes:
    """Pack a list of tile indices + pixel data into one binary WS message."""
    out = bytearray(struct.pack("<BBHHBB", 1, 0, seq & 0xFFFF, len(tiles), TILE, 0))
    for idx in tiles:
        row, col = divmod(idx, COLS)
        tile = frame565[row * TILE:(row + 1) * TILE, col * TILE:(col + 1) * TILE]
        out += struct.pack("<H", idx)
        out += tile.astype("<u2").tobytes()
    return bytes(out)
