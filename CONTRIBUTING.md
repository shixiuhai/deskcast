# 参与开发（Contributing）

感谢愿意改进 DeskCast。本文写给准备提交代码、修复问题或接手维护的开发者；完整开发与发布步骤见 [docs/development.md](docs/development.md)。

## 快速开始

```bash
# 主机端（Python 3.10+）
cd host
python3 -m venv .venv && .venv/bin/pip install -r requirements-dev.txt
.venv/bin/python -m pytest -q tests/test_deskcast.py      # 23 passed
.venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098

# 固件（PlatformIO，espressif32@6.13.0）
cd firmware/deskcast_device
pio run                     # Flash / RAM 用量
pio run -t upload           # CP2102 /dev/ttyUSB0，115200
# 串口 115200：status / spitest / portal / reboot
```

硬件接线见 [docs/wiring.md](docs/wiring.md)，协议与架构见 [docs/implementation.md](docs/implementation.md)，需求与验收见 [docs/requirements.md](docs/requirements.md)。

## 开发约定

- **Python**：所有 import 放文件顶部，包内使用绝对导入（`from deskcast_host.xxx import ...`），不要相对导入；目录/文件用语义化英文名，不使用 `m0`/`m1` 这类编号。
- **固件**：关键流程写中文注释；改动协议时同步主机端编码、固件解析、`docs/implementation.md §5` 与 `docs/development.md` 的协议同步规则。
- **Web 控制台**：无构建步骤，改 `host/deskcast_host/web/` 后浏览器强刷并补 pytest 标记检查；确认/警告/输入弹窗使用页面自定义模态框，不使用浏览器原生 `confirm()/alert()/prompt()`。
- **配置与凭据**：`firmware/deskcast_device/include/secrets.h`、`docs/private-notes.md`、`.venv`、`.pio`、日志、本机 `deskcast.json` 不入库。公开 Release 固件必须在没有 `secrets.h` 的情况下编译，并用 `strings` 确认不含 SSID/密码/主机 IP。
- **版本与文档**：行为变化同时更新 `CHANGELOG.md`、`docs/implementation.md` 状态/对照表、相关 README；主机版本在 `host/deskcast_host/__init__.py::__version__`，固件版本在 `firmware/deskcast_device/src/main.cpp::FW_VERSION`。

## 提交前自检

1. 主机端：`pytest -q tests/test_deskcast.py` 全部通过。
2. 固件：`pio run` 不超 app 分区（1.875MB），串口 `status` 正常；改 SPI/显示相关时在目标板跑 `spitest` 应 `bad=0`（默认 40MHz；80MHz 在当前硬件校验失败，不要默认启用）。
3. 实机：Web 控制台能连接设备、投屏窗口/区域、切换方向/镜像、发送中文通知；高变化视频/裁边 JPEG 模式无 `drawJpg failed` 补刷。
4. 仓库无凭据、无私有笔记、无构建产物；`git diff` 与文档同步。

## 问题与改动建议

- 提交 issue/PR 时写清：硬件（ESP32 型号/屏型号/接线）、固件版本、主机版本、复现步骤、串口/主机日志关键行。
- 较大改动（协议、分区、依赖替换、发布流程）请先开 issue 说明方案与回滚方式，再提交代码。
- 许可证：MIT（见 [LICENSE](LICENSE)）。
