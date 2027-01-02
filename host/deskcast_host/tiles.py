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

A full 480x320 frame is 30x20 = 600 tiles. Tiles are ordered in row-major
runs (same row, contiguous columns) inside each WebSocket message; the
device coalesces a run into one wide pushImage call. At most 16 tiles
(~8.2 KB) per message, well under the ESP32 WebSocket 15 KB frame limit.
"""
from __future__ import annotations

import struct

import numpy as np
from PIL import Image

W, H, TILE = 480, 320, 16
COLS, ROWS = W // TILE, H // TILE
ALL_TILES = list(range(COLS * ROWS))
MAX_TILES_PER_MSG = 16


def to565(img: Image.Image) -> np.ndarray:
    """Convert a PIL RGB image (480x320) into a uint16 RGB565 array."""
    a = np.asarray(img.convert("RGB"), dtype=np.uint16)
    r, g, b = a[..., 0], a[..., 1], a[..., 2]
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def tile_diff(prev: np.ndarray | None, cur: np.ndarray) -> list[int]:
    """Return indices of 16x16 tiles that changed between two frames.

    Supports both landscape 480x320 (30x20) and portrait 320x480 (20x30)
    frames: grid shape is derived from `cur`, so the same 600 tiles work for
    any orientation divisible by 16. `prev is None` means full keyframe.
    """
    rows, cols = cur.shape[0] // TILE, cur.shape[1] // TILE
    total = cols * rows
    if prev is None or prev.shape != cur.shape:
        return list(range(total))
    diff = prev != cur
    tile_changed = diff.reshape(rows, TILE, cols, TILE).any(axis=(1, 3))
    return np.flatnonzero(tile_changed.ravel()).tolist()


def pack_tiles(tiles: list[int], max_tiles: int = MAX_TILES_PER_MSG,
               cols: int = COLS, rows: int = ROWS) -> list[list[int]]:
    """Order changed tiles into row-major contiguous runs and batch them.

    A run is consecutive columns in the same tile row (max `max_tiles` wide).
    Multiple runs from small diffs are packed together while the batch stays
    <= `max_tiles`; full-frame keyframes therefore become batches of 16/14
    tiles per row (landscape 30x20 -> 40 messages; portrait 20x30 -> 60).
    """
    uniq = sorted(set(int(t) for t in tiles if 0 <= int(t) < cols * rows))
    if not uniq:
        return []
    runs: list[list[int]] = []
    cur: list[int] = []
    prev_row = prev_col = -1
    for idx in uniq:
        row, col = divmod(idx, cols)
        contiguous = cur and row == prev_row and col == prev_col + 1 and len(cur) < max_tiles
        if not contiguous and cur:
            runs.append(cur)
            cur = []
        cur.append(idx)
        prev_row, prev_col = row, col
    if cur:
        runs.append(cur)
    batches: list[list[int]] = []
    batch: list[int] = []
    for run in runs:
        if batch and len(batch) + len(run) > max_tiles:
            batches.append(batch)
            batch = []
        batch.extend(run)
    if batch:
        batches.append(batch)
    return batches


def rect_tiles(x: int, y: int, w: int, h: int,
               cols: int = COLS, rows: int = ROWS) -> list[int]:
    """Return tile indices intersecting the given pixel rectangle."""
    x0 = max(0, int(x) // TILE)
    y0 = max(0, int(y) // TILE)
    x1 = min(cols, (int(x) + int(w) + TILE - 1) // TILE)
    y1 = min(rows, (int(y) + int(h) + TILE - 1) // TILE)
    return [r * cols + c for r in range(y0, y1) for c in range(x0, x1)]


def build_msg(frame565: np.ndarray, tiles: list[int], seq: int) -> bytes:
    """Pack a list of tile indices + pixel data into one binary WS message."""
    cols = frame565.shape[1] // TILE
    out = bytearray(struct.pack("<BBHHBB", 1, 0, seq & 0xFFFF, len(tiles), TILE, 0))
    for idx in tiles:
        row, col = divmod(idx, cols)
        tile = frame565[row * TILE:(row + 1) * TILE, col * TILE:(col + 1) * TILE]
        out += struct.pack("<H", idx)
        out += tile.astype("<u2").tobytes()
    return bytes(out)
