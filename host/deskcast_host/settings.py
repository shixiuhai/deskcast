"""主机持久化设置（deskcast.json）：保存在启动程序时的当前执行目录，方便迁移。"""
from __future__ import annotations

import json
from pathlib import Path

DEFAULT_SETTINGS = {"device_address": "", "fps": 10}


def default_settings_path() -> Path:
    """配置文件路径：当前工作目录下的 deskcast.json（首次启动自动生成）。"""
    return Path.cwd() / "deskcast.json"


def load_settings(path: Path | str | None = None) -> dict:
    """读取 deskcast.json；文件不存在或格式错误时返回空字典。"""
    p = Path(path) if path is not None else default_settings_path()
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def save_settings(data: dict, path: Path | str | None = None) -> None:
    """原子写入 deskcast.json（先写临时文件再替换，自动创建父目录）。"""
    p = Path(path) if path is not None else default_settings_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.with_name(p.name + ".tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    tmp.replace(p)


def ensure_settings_file(path: Path | str | None = None) -> dict:
    """首次运行在当前目录生成 deskcast.json 并返回设置。"""
    p = Path(path) if path is not None else default_settings_path()
    data = dict(DEFAULT_SETTINGS)
    data.update(load_settings(p))
    if not p.exists():
        save_settings(data, p)
    return data
