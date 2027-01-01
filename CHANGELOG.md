# Changelog

## v0.2.1 (2027-01-01)

### 新增
- **触摸（XPT2046）**
  - 固件：独立 HSPI 驱动（SCLK=GPIO25、MOSI=GPIO26、MISO=GPIO34、CS=GPIO33，IRQ=GPIO35 可选，1MHz），不与显示 VSPI 冲突
  - 4 点触摸校准（`lcd.calibrateTouch`），8 个 `uint16` 参数存入 NVS `deskcast/tcal`，开机自动加载；串口打印保存值/加载状态
  - 点按关闭正在显示的通知浮层（`notify_ack action=dismissed` + 顶部 96px `refresh_rect`）
  - 触发入口：WebSocket `{"type":"cmd","name":"touch_cal"}` 或串口命令 `cal`
  - 固件更新后 `FW_VERSION` 变为 `v0.2.1`（hello、设备 HTTP `GET /`、串口日志）
- **主机端**
  - `Agent.send_command(name)` 与 `POST /api/device/calibrate`（向在线设备下发 `touch_cal`）
  - Web 控制台新增「触摸校准」按钮
  - 版本号 `0.2.1`

### 文档与测试
- `docs/wiring.md` 补触摸接线表、校准/使用/排障步骤；`docs/implementation.md` 增加触摸章节与 D-08 实现对照；`docs/development.md` 增加触摸回归清单与干净固件发布注意事项
- `pytest` 11 项通过（新增 `/api/device/calibrate` 接口检查）
- 实测：Web 触发校准 → 4 点点击完成 → NVS 保存 → 复位后 `[TOUCH] calibration loaded from NVS` 并自动重连

## v0.2.0 (2027-01-01)

### 新增
- **ESP32 固件**（`firmware/deskcast_device`）
  - 16×16 RGB565 瓦片直写（ILI9488，SPI 27MHz），无整帧缓冲
  - 中文通知浮层（LovyanGFX `efontCN_16`，顶部 96px）：超时 / BOOT 短按关闭，关闭后 `refresh_rect` 自动补发被遮挡瓦片
  - **AP 配网门户**：长按 BOOT 2.5s 开 `DeskCast-XXXX`（192.168.4.1），异步扫描 2.4G WiFi、保存 NVS、连上自动关 AP；失败只重试 STA
  - **OTA**：设备 HTTP `/ota`（Update 库），双 app 分区表 `partitions.csv`（各 1.875MB）
  - 串口调试命令：`status` / `portal` / `reboot`
- **主机端**（`host/deskcast_host`，Linux/Windows 同一套代码）
  - FastAPI + WebSocket 设备服务（`:8098`），Web 控制台：设备状态/预览/显示器截图拖拽框选/**窗口列表选择**/通知/日志/**OTA 上传**
  - 瓦片差分、keyframe、强制区域刷新、通知历史、内存日志
  - 抓屏源：内置测试画面、区域抓屏（mss，X11/Windows）、按窗口跟随抓屏（X11: xdotool；Windows: pywin32）
  - 通知：`POST /api/notify`、CLI `notify`、Linux D-Bus 通知监听（`--notify-listen`）
  - 托盘模式（pystray，`--no-tray` 可关）+ PyInstaller 单文件可执行（`scripts/build_linux.sh` / `build_windows.ps1`）
- **工程**
  - 单元/接口测试（`host/tests/test_deskcast.py`，11 项）、GitHub Actions CI（固件构建 + 测试 + Linux/Windows 单文件打包）
  - 文档：`requirements.md`、`implementation.md`、`development.md`、`wiring.md`、`README.md`；MIT LICENSE
