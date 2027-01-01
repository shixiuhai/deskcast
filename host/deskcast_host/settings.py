"""Persistent host settings stored in `deskcast.json` next to the working directory."""
from __future__ import annotations

import json
from pathlib import Path

DEFAULT_SETTINGS = {"device_address": "", "fps": 10}


def default_settings_path() -> Path:
    """Config file lives in the current working directory for easy portability."""
    return Path.cwd() / "deskcast.json"


def load_settings(path: Path | str | None = None) -> dict:
    """Load settings JSON; missing or invalid files yield an empty dict."""
    p = Path(path) if path is not None else default_settings_path()
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_settings(data: dict, path: Path | str | None = None) -> None:
    """Atomically write settings JSON (creates the parent directory)."""
    p = Path(path) if path is not None else default_settings_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.with_name(p.name + ".tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    tmp.replace(p)


def ensure_settings_file(path: Path | str | None = None) -> dict:
    """Create `deskcast.json` in the working directory on first run and return settings."""
    p = Path(path) if path is not None else default_settings_path()
    data = dict(DEFAULT_SETTINGS)
    data.update(load_settings(p))
    if not p.exists():
        save_settings(data, p)
    return data
