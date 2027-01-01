# Changelog

## v0.2.2 (2027-01-01)

### 新增
- **设备地址配置（控制台一键回连）**
  - 固件：设备 HTTP 新增 `GET /config` 与 `POST /config`（校验主机地址 → 写 NVS → 断开旧 WebSocket 并立即重连），版本 `v0.2.2`
  - 主机端：`POST /api/device/connect`（`{"address":"192.168.1.50"}`）自动探测本机到设备的 LAN IP，调设备 `POST /config` 下发本机地址:端口；`GET /api/settings`
  - 控制台新增「设备连接」面板：填 ESP32 地址 → 点「连接 / 应用」→ 设备 1 秒左右自动上线
  - 配置文件 `deskcast.json` 在当前执行目录首次启动时生成，保存 `device_address` 与 `fps`，Web 修改后写回，迁移目录可直接带走
  - OTA 在没有在线设备时可退回使用已配置设备地址
- **Web 控制台**
  - 亮色 / 暗色主题切换（顶栏按钮，记忆到 localStorage，默认跟随系统）
  - 独立 **API 文档页** `/api-docs`：通知推送、投屏源、设备连接、状态日志、OTA、WebSocket 协议、设备 HTTP 接口，以及 curl / Python / JS / 命令行示例，代码块一键复制
  - 控制台顶栏导航与通知面板提供 API 文档入口；样式抽到 `style.css`、主题逻辑 `theme.js`
- **发布产物**
  - GitHub Release 提供 Windows 与 Linux 单文件可执行程序及干净固件 `deskcast-v0.2.2-firmware-clean.bin`

### 测试
- `pytest` 12 项通过（新增 `/api-docs`、静态资源、设备地址校验与配置持久化）
- 实测：控制台配置设备地址 → 设备 HTTP `/config` 保存并重连（约 1s）、`deskcast.json` 写入地址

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
