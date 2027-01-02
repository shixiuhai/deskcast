"""Frame sources for DeskCast host.

Supported sources:
  * PatternSource  - built-in animated test pattern (no desktop needed)
  * RegionSource   - capture a desktop rectangle (mss; X11 / Windows / macOS)
  * WindowSource   - follow a selected window's geometry and capture it
                     (X11 via xdotool, Windows via pywin32; Wayland portal is a
                     separate future source)

All imports live at the top of the file (project convention).
"""
from __future__ import annotations

import ctypes
import io
import os
import platform
import shutil
import subprocess
import time

from PIL import Image

try:
    import mss
except Exception:  # pragma: no cover - optional at import time
    mss = None

try:  # Windows only; absent on Linux/macOS
    import win32gui
except Exception:  # pragma: no cover
    win32gui = None

from deskcast_host.pattern import make_pattern_frame
from deskcast_host.tiles import W, H


class SourceError(RuntimeError):
    """Raised when a frame source cannot capture (no display, window closed, ...)."""


class _WinRect(ctypes.Structure):
    _fields_ = [("left", ctypes.c_long), ("top", ctypes.c_long),
                ("right", ctypes.c_long), ("bottom", ctypes.c_long)]


def _init_windows_dpi() -> None:
    """Windows DPI 感知：让 win32 窗口坐标与 mss 截图使用同一套物理像素。"""
    if platform.system() != "Windows":
        return
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(2)
    except Exception:
        try:
            ctypes.windll.user32.SetProcessDPIAware()
        except Exception:
            pass


def _is_windows_cloaked(hwnd: int) -> bool:
    """判断 UWP 挂起/不可见窗口（DWMWA_CLOAKED = 14），窗口列表里过滤掉。"""
    try:
        cloaked = ctypes.c_int(0)
        res = ctypes.windll.dwmapi.DwmGetWindowAttribute(
            int(hwnd), 14, ctypes.byref(cloaked), ctypes.sizeof(cloaked))
        return res == 0 and cloaked.value != 0
    except Exception:
        return False


def _windows_window_rect(hwnd: int) -> tuple[int, int, int, int]:
    """窗口可见边框：优先 DWM 扩展边框（去掉阴影），失败退回 GetWindowRect。"""
    try:
        rect = _WinRect()
        res = ctypes.windll.dwmapi.DwmGetWindowAttribute(
            int(hwnd), 9, ctypes.byref(rect), ctypes.sizeof(rect))
        if res == 0 and rect.right > rect.left and rect.bottom > rect.top:
            return int(rect.left), int(rect.top), int(rect.right), int(rect.bottom)
    except Exception:
        pass
    left, top, right, bottom = win32gui.GetWindowRect(int(hwnd))
    return int(left), int(top), int(right), int(bottom)


_init_windows_dpi()


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------
def _parse_xdotool_geometry(output: str) -> dict:
    """Parse `xdotool getwindowgeometry --shell` output into a rect dict."""
    geo: dict[str, str] = {}
    for line in output.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            geo[k.strip()] = v.strip()
    return {
        "left": int(geo["X"]),
        "top": int(geo["Y"]),
        "width": max(1, int(geo["WIDTH"])),
        "height": max(1, int(geo["HEIGHT"])),
    }


def _run(cmd: list[str], timeout: float = 2.0) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def fit_rect(sw: int, sh: int, width: int = W, height: int = H) -> tuple[int, int, int, int]:
    """等比缩放后在画布中的有效内容矩形 (x, y, w, h)，与 fit_to_canvas 完全一致。"""
    width = max(1, int(width))
    height = max(1, int(height))
    sw = max(1, int(sw))
    sh = max(1, int(sh))
    if (sw, sh) == (width, height):
        return (0, 0, width, height)
    scale = min(width / sw, height / sh)
    nw = max(1, min(width, int(round(sw * scale))))
    nh = max(1, min(height, int(round(sh * scale))))
    return ((width - nw) // 2, (height - nh) // 2, nw, nh)


def fit_to_canvas(img: Image.Image, width: int = W, height: int = H,
                  bg: tuple[int, int, int] = (0, 0, 0)) -> Image.Image:
    """等比缩放并居中放到 width×height 画布，空白处用 bg 补边（不拉伸）。

    例如 1920×1080 -> 480×270 内容 + 上下各 25px 黑边；1080×1920 -> 180×320
    内容 + 左右各 150px 黑边。缩放用 BICUBIC，兼顾文字清晰度和抓屏 CPU 开销。
    """
    src = img.convert("RGB")
    width = max(1, int(width))
    height = max(1, int(height))
    sw, sh = src.size
    if (sw, sh) == (width, height):
        return src
    x, y, nw, nh = fit_rect(sw, sh, width, height)
    resized = src.resize((nw, nh), Image.BICUBIC)
    if (nw, nh) == (width, height):
        return resized
    canvas = Image.new("RGB", (width, height), bg)
    canvas.paste(resized, (x, y))
    return canvas


def _sct_grab(rect: dict, sct_holder: list,
              out_w: int = W, out_h: int = H) -> Image.Image:
    """Grab a rect with a cached mss instance and fit it into out_w×out_h canvas."""
    if mss is None:
        raise SourceError("mss 不可用：请先安装 requirements.txt 依赖")
    if not sct_holder:
        try:
            sct_holder.append(mss.mss())
        except Exception as e:
            raise SourceError(f"无法打开显示抓取（DISPLAY 是否设置？）: {e}") from e
    try:
        shot = sct_holder[0].grab(rect)
    except Exception as e:
        raise SourceError(f"抓取失败: {e}") from e
    img = Image.frombytes("RGB", shot.size, shot.rgb)
    return fit_to_canvas(img, out_w, out_h)


def _close_sct(sct_holder: list) -> None:
    if sct_holder:
        try:
            sct_holder[0].close()
        except Exception:
            pass
        sct_holder.clear()


# --------------------------------------------------------------------------
# sources
# --------------------------------------------------------------------------
class PatternSource:
    kind = "pattern"

    def __init__(self, canvas_w: int = W, canvas_h: int = H) -> None:
        self.n = 0
        self.canvas_w = int(canvas_w)
        self.canvas_h = int(canvas_h)
        self.content_rect = fit_rect(W, H, self.canvas_w, self.canvas_h)

    def set_canvas(self, width: int, height: int) -> None:
        self.canvas_w = int(width)
        self.canvas_h = int(height)
        self.content_rect = fit_rect(W, H, self.canvas_w, self.canvas_h)

    def grab(self) -> Image.Image:
        img = make_pattern_frame(time.time(), self.n)
        self.n += 1
        if (self.canvas_w, self.canvas_h) == (W, H):
            return img
        return fit_to_canvas(img, self.canvas_w, self.canvas_h)

    def close(self) -> None:
        pass


class RegionSource:
    """Capture a rectangle of the desktop and fit it into the active canvas."""

    kind = "region"

    def __init__(self, left: int = 0, top: int = 0, width: int = 480, height: int = 320,
                 canvas_w: int = W, canvas_h: int = H) -> None:
        self.rect = {
            "left": int(left), "top": int(top),
            "width": max(1, int(width)), "height": max(1, int(height)),
        }
        self.canvas_w = int(canvas_w)
        self.canvas_h = int(canvas_h)
        self._sct: list = []
        self.content_rect = fit_rect(self.rect["width"], self.rect["height"], self.canvas_w, self.canvas_h)

    def set_canvas(self, width: int, height: int) -> None:
        self.canvas_w = int(width)
        self.canvas_h = int(height)
        self.content_rect = fit_rect(self.rect["width"], self.rect["height"], self.canvas_w, self.canvas_h)

    def grab(self) -> Image.Image:
        img = _sct_grab(self.rect, self._sct, self.canvas_w, self.canvas_h)
        self.content_rect = fit_rect(self.rect["width"], self.rect["height"], self.canvas_w, self.canvas_h)
        return img

    def close(self) -> None:
        _close_sct(self._sct)


class WindowSource:
    """Follow one window and capture its current geometry.

    Linux X11 needs `xdotool`; Windows needs `pywin32` for window geometry.
    If the window is covered by another window the captured pixels follow
    what is on screen (occlusion-free WGC capture can be added later).
    """

    kind = "window"

    def __init__(self, window_id: str, title: str = "",
                 canvas_w: int = W, canvas_h: int = H) -> None:
        self.window_id = str(window_id)
        self.title = title
        self.canvas_w = int(canvas_w)
        self.canvas_h = int(canvas_h)
        self._sct: list = []
        self._geom: dict | None = None
        self._geom_at = 0.0
        self.content_rect = (0, 0, self.canvas_w, self.canvas_h)

    def set_canvas(self, width: int, height: int) -> None:
        self.canvas_w = int(width)
        self.canvas_h = int(height)
        self.content_rect = (0, 0, self.canvas_w, self.canvas_h)

    def _geometry(self) -> dict:
        system = platform.system()
        if system == "Windows":
            if win32gui is None:
                raise SourceError("Windows 窗口抓取需要安装 pywin32")
            try:
                hwnd = int(self.window_id)
                if not win32gui.IsWindow(hwnd):
                    raise SourceError("窗口不存在或已关闭")
                if not win32gui.IsWindowVisible(hwnd) or win32gui.IsIconic(hwnd):
                    raise SourceError("窗口已隐藏或最小化")
                if _is_windows_cloaked(hwnd):
                    raise SourceError("窗口不可见（已挂起/被遮挡的 UWP 窗口）")
                left, top, right, bottom = _windows_window_rect(hwnd)
            except SourceError:
                raise
            except Exception as e:
                raise SourceError(f"获取窗口位置失败: {e}") from e
            if right - left < 20 or bottom - top < 20:
                raise SourceError("窗口尺寸无效")
            return {"left": left, "top": top, "width": right - left, "height": bottom - top}

        if not os.environ.get("DISPLAY") or not shutil.which("xdotool"):
            raise SourceError("窗口抓取需要 X11 DISPLAY 与 xdotool")
        try:
            r = _run(["xdotool", "getwindowgeometry", "--shell", self.window_id])
        except Exception as e:
            raise SourceError(f"获取窗口位置失败: {e}") from e
        if r.returncode != 0 or "WIDTH=" not in r.stdout:
            raise SourceError("窗口不存在或已关闭")
        return _parse_xdotool_geometry(r.stdout)

    def grab(self) -> Image.Image:
        now = time.time()
        if self._geom is None or now - self._geom_at > 0.25:
            self._geom = self._geometry()
            self._geom_at = now
        self.content_rect = fit_rect(self._geom["width"], self._geom["height"],
                                     self.canvas_w, self.canvas_h)
        return _sct_grab(self._geom, self._sct, self.canvas_w, self.canvas_h)

    def close(self) -> None:
        _close_sct(self._sct)


# --------------------------------------------------------------------------
# enumeration / screenshots
# --------------------------------------------------------------------------
def list_monitors() -> list[dict]:
    """Return physical monitors (index 0 = virtual union of all monitors is skipped)."""
    if mss is None:
        raise SourceError("mss 不可用：请先安装 requirements.txt 依赖")
    try:
        with mss.mss() as sct:
            mons = list(sct.monitors)
    except Exception as e:
        raise SourceError(f"无法枚举显示器（DISPLAY 是否设置？）: {e}") from e
    out: list[dict] = []
    for i, m in enumerate(mons):
        if i == 0:
            continue
        out.append({
            "index": i,
            "left": int(m["left"]), "top": int(m["top"]),
            "width": int(m["width"]), "height": int(m["height"]),
            "name": f"显示器 {i}",
        })
    return out


def list_windows() -> list[dict]:
    """List visible top-level windows.

    Returns entries: {"id": str, "title": str, "x", "y", "width", "height"}.
    Linux X11 uses xdotool; Windows uses pywin32. Wayland/headless returns [].
    """
    system = platform.system()
    if system == "Windows":
        if win32gui is None:
            raise SourceError("Windows 窗口枚举需要 pywin32（请安装 requirements.txt 或使用最新 Windows 版 exe）")
        windows: list[dict] = []
        skip_titles = {"Program Manager", "Default IME", "MSCTFIME UI"}

        def _cb(hwnd, _extra):
            try:
                if not win32gui.IsWindowVisible(hwnd) or win32gui.IsIconic(hwnd):
                    return True
                ex_style = win32gui.GetWindowLong(hwnd, -20)  # GWL_EXSTYLE
                if ex_style & 0x00000080:  # WS_EX_TOOLWINDOW
                    return True
                if _is_windows_cloaked(hwnd):
                    return True
                title = win32gui.GetWindowText(hwnd).strip()
                if not title or title in skip_titles:
                    return True
                left, top, right, bottom = _windows_window_rect(hwnd)
                if right - left < 80 or bottom - top < 60:
                    return True
                windows.append({
                    "id": str(hwnd), "title": title,
                    "x": int(left), "y": int(top),
                    "width": int(right - left), "height": int(bottom - top),
                })
            except Exception:
                pass
            return True

        try:
            win32gui.EnumWindows(_cb, None)
        except Exception as e:
            raise SourceError(f"Windows 窗口枚举失败: {e}") from e
        return windows

    # Linux / X11
    if not os.environ.get("DISPLAY") or not shutil.which("xdotool"):
        return []
    try:
        r = _run(["xdotool", "search", "--onlyvisible", "--name", ".*"])
    except Exception:
        return []
    if r.returncode != 0:
        return []
    out: list[dict] = []
    seen: set[tuple] = set()
    for wid in r.stdout.split():
        try:
            name_r = _run(["xdotool", "getwindowname", wid])
            title = name_r.stdout.strip()
            if not title:
                continue
            geo_r = _run(["xdotool", "getwindowgeometry", "--shell", wid])
            if geo_r.returncode != 0 or "WIDTH=" not in geo_r.stdout:
                continue
            rect = _parse_xdotool_geometry(geo_r.stdout)
            if rect["width"] < 80 or rect["height"] < 60:
                continue
            key = (title, rect["left"], rect["top"], rect["width"], rect["height"])
            if key in seen:  # frame/child duplicates from some toolkits
                continue
            seen.add(key)
            out.append({
                "id": str(wid), "title": title,
                "x": rect["left"], "y": rect["top"],
                "width": rect["width"], "height": rect["height"],
            })
        except Exception:
            continue
    return out


def window_png(window_id: str, max_width: int = 480) -> tuple[bytes, tuple[int, int]]:
    """抓取指定窗口当前区域并缩放到 480x320，返回 PNG（控制台窗口实时预览用）。"""
    wid = str(window_id or "").strip()
    if not wid:
        raise SourceError("window_id required")
    src = WindowSource(wid)
    try:
        img = src.grab()
    except SourceError:
        raise
    except Exception as e:
        raise SourceError(f"窗口抓取失败: {e}") from e
    finally:
        src.close()
    if img.width > max_width:
        img = img.resize((max_width, int(img.height * max_width / img.width)), Image.BILINEAR)
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue(), img.size


def screenshot_png(monitor: int = 1, max_width: int = 960) -> tuple[bytes, tuple[int, int], tuple[int, int]]:
    """Grab a full monitor and return (png_bytes, original_size, scaled_size)."""
    if mss is None:
        raise SourceError("mss 不可用：请先安装 requirements.txt 依赖")
    try:
        with mss.mss() as sct:
            mons = list(sct.monitors)
            if monitor < 1 or monitor >= len(mons):
                if len(mons) <= 1:
                    raise SourceError("没有可用的显示器（headless？）")
                monitor = 1
            m = mons[monitor]
            shot = sct.grab(m)
            img = Image.frombytes("RGB", shot.size, shot.rgb)
    except SourceError:
        raise
    except Exception as e:
        raise SourceError(f"截屏失败: {e}") from e
    orig = img.size
    if img.width > max_width:
        img = img.resize((max_width, int(img.height * max_width / img.width)), Image.BILINEAR)
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue(), orig, img.size
