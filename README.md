# DeskCast

ESP32 + 3.5" 480×320 TFT（ILI9488）做的局域网「**窗口投影 + 通知**」副屏。
主机端（Windows / Linux 同一套代码）启动后内置 **Web 管理台**（默认 `http://<主机IP>:8098/`），在浏览器里选显示器/框选区域、发通知、看设备状态；ESP32 端用 16×16 瓦片增量直写屏幕，并显示中文通知浮层。

> DeskCast 专注「窗口/区域投影 + 通知」：不做系统资源看板，不做语音，不做视频播放。

## 下载即用

到 [GitHub Releases](https://github.com/shixiuhai/deskcast/releases) 下载对应平台的单文件：

- Windows：`deskcast-host-windows-x64.exe`
- Linux：`deskcast-host-linux-x64`（`chmod +x` 后运行）
- 固件：`deskcast-vX.Y.Z-firmware-clean.bin`（不含任何 WiFi 凭据，可用 Web 控制台 OTA 或 `pio run -t upload` 烧录）

双击/运行后会启动托盘和内置 Web 控制台（默认 `http://<本机IP>:8098/`，托盘菜单可打开），当前执行目录会生成 `deskcast.json` 配置文件。ESP32 连上同一 WiFi 后，在控制台「设备连接」里填它的 IP（例如 `192.168.1.50`）点「连接 / 应用」，主机把本机地址推给 ESP32，设备会自动连上来，接着就能投屏和收通知；地址和 fps 保存在 `deskcast.json`，迁移时带上这个文件即可。

## 当前已实现（2027-01-01）

- **瓦片投影**：主机抓屏 → 16×16 RGB565 差分 → WebSocket 二进制帧 → ESP32 `pushImage` 直写（无整帧缓冲）；静止零流量，keyframe 600 块。
- **Web 控制台** `:8098`：设备连接（填 ESP32 地址一键配置回连）、设备状态（IP/RSSI/heap/帧率/带宽）、当前输出预览、显示器截图拖拽框选区域、源切换（测试画面 / 屏幕区域 / 窗口）、通知测试与历史、实时日志、OTA 上传、触摸校准；支持**亮色 / 暗色主题**切换；内置独立 **API 文档页** `/api-docs`（通知推送、投屏源、设备连接、OTA、WebSocket 协议与调用示例）。
- **设备地址配置**：`POST /api/device/connect` 把主机地址经设备 HTTP `POST /config` 推给 ESP32，设备保存 NVS 并立即重连；无需再登录配网页面。配置文件 `deskcast.json` 生成在当前执行目录，记录设备地址与 fps。
- **通知**：`POST /api/notify` 与 CLI `notify` 子命令；设备端顶部 96px 中文浮层（LovyanGFX `efontCN_16`），超时、BOOT 键或点按屏幕关闭，关闭后设备发 `refresh_rect`，主机自动补发被遮挡的 180 块瓦片。
- **触摸**（v0.2.1 起，v0.2.3 扩展为屏上管理界面）：XPT2046 接独立 HSPI（D25/D26/D34/D33），4 点校准参数存 NVS；点击通知关闭浮层；**右上角常驻「WiFi 设置」按钮**随时打开状态菜单（WiFi/IP/主机 WS/时间/固件/内存），可**扫描 2.4G WiFi 列表**、用**屏上键盘**输入密码或手动添加、查看**连接进度和结果**（成功页显示 IP、信号、时间，5 秒后自动返回投屏）；连接后通过 NTP 显示日期时间（UTC+8）。长按 BOOT 的网页配网门户保留作兜底。
- **测试画面源**：时钟 + 伪终端 + 色条 + 移动块，用于不发抓屏也能验证链路。
- **AP 配网**：长按 BOOT 2.5s 开 SoftAP（`DeskCast-XXXX`），手机连上访问 `http://192.168.4.1` 选 2.4G WiFi + 填主机地址；保存 NVS，连上后自动关热点；连接失败只重试 STA，不自动开 AP。
- **分区表**：自定义 4MB 分区（OTA 双 app 各 1.875MB），当前固件占 68.2%。
- **抓屏源**：测试画面；显示器区域抓屏（`mss`，X11/Windows）；窗口列表 + 跟随抓屏（Linux X11 `xdotool`、Windows `pywin32`；Xvfb 实测）；Wayland portal 待实现。
- **OTA**：Web 控制台选 `.bin` 上传 → 设备 `/ota`（Update 库写备用 app 分区）→ 自动重启；已用测试镜像实测通过。
- **桌面集成**：Linux D-Bus 桌面通知监听（`--notify-listen`）；托盘模式（pystray，`--no-tray` 可关）；PyInstaller 单文件（`scripts/build_linux.sh` 已构建验证，Windows 用 `build_windows.ps1` / CI）。
- **测试/CI**：`pytest` 12 项通过；GitHub Actions 构建固件 + 测试 + Linux/Windows 单文件。

## 文档

- [需求设计](docs/requirements.md) — 功能/非功能需求、协议草案、验收标准、里程碑
- [实现说明](docs/implementation.md) — 设计思路、架构图、**需求→代码对照**、协议与 API、运行方法、技术债、路线图
- [3.5" TFT ↔ ESP32 接线](docs/wiring.md) — 显示 9 针 + 触摸 5 针完整接线表、ESP32 针脚位置图、引脚占用总览、触摸校准与排查
- [开发与发布指南](docs/development.md) — 环境搭建、代码地图、改代码/加功能、编译烧录、打包发布、故障排查、交接清单

## 快速开始

### 1) 烧录固件

```bash
# 可选：WiFi/主机默认值放 firmware/deskcast_device/include/secrets.h（已 .gitignore）；
# 也可以不写，上电后长按 BOOT 2.5s 用手机配网（http://192.168.4.1）
# 若 /dev/ttyUSB0 被其他程序占用（fuser -v /dev/ttyUSB0），先停掉
export PLATFORMIO_CORE_DIR=~/.platformio
cd firmware/deskcast_device
pio run -t upload
```

### 2) 启动主机端（Linux；Windows 由 CI/脚本打包）

```bash
cd host
python3 -m venv --system-site-packages .venv
.venv/bin/pip install -r requirements.txt
.venv/bin/python -m deskcast_host --host 0.0.0.0 --port 8098 --fps 10
```

（真实桌面默认显示托盘；无桌面/服务器用 `--no-tray`，如 `DISPLAY=:99 ... --no-tray`。Linux 单文件：`scripts/build_linux.sh` → `dist/deskcast-host`。）

### 3) 使用

- 浏览器打开 `http://<主机IP>:8098/` → 选显示器、截图拖拽框选、点「应用投屏」。
- 发通知：

```bash
.venv/bin/python -m deskcast_host notify "构建完成" "耗时 42s"
# 或
curl -X POST http://127.0.0.1:8098/api/notify \
  -H 'Content-Type: application/json' \
  -d '{"title":"测试通知","body":"中文正文","priority":"normal","sound":"ding"}'
```

- 设备连上后：屏幕显示实时画面，右上角常驻「WiFi 设置」按钮；通知从顶部弹出浮层，4–30s 自动消失，按 BOOT 键或点屏幕关闭。
- 换 WiFi：点屏幕右上角「WiFi 设置」→「切换 WiFi」→ 选网络 → 屏上键盘输密码（或点「手动输入」填隐藏网络）→ 等待连接完成，成功页显示 IP 与时间。
- 新设备/新电脑：在控制台「设备连接」填 ESP32 的 IP 点「连接 / 应用」，设备自动回连；地址保存在当前目录 `deskcast.json`。
- 触摸不准时：Web 控制台点「触摸校准」（或串口发 `cal`），按屏幕提示依次点四个角点，点完自动保存。
- 想直接调用接口：打开控制台右上角「API 文档」，或用 `curl`/Python 调 `/api/notify`（页面里有复制即用的示例）。

## 目录

```
deskcast/
├── LICENSE               MIT
├── docs/                 需求 / 实现 / 开发指南 / 接线
├── firmware/
│   ├── tft_bringup/      屏幕点亮与面板配置诊断（ILI9488/ST7796 × invert 轮换）
│   └── deskcast_device/  ESP32 固件：WiFi + 瓦片渲染 + 通知浮层 + 触摸 + 配网/OTA
└── host/
    ├── deskcast_host/    Python 主机端（FastAPI + WebSocket + Web 控制台）
    │   └── web/index.html
    └── tools/test_window.py  区域抓取测试窗口
```

## 路线图（详见 implementation.md §8–§9）

- [x] 自定义分区表（OTA 双 app 各 1.875MB）
- [x] AP 配网门户：长按 BOOT 2.5s 开 `DeskCast-xxxx`，手机访问 `192.168.4.1` 配置，成功后关 AP
- [x] OTA 固件上传（`/api/ota` → 设备 `/ota`，实测通过）；自动回滚待做
- [x] 窗口列表 + 选窗口跟随抓屏（Linux X11 xdotool / Windows pywin32）；WGC 抗遮挡与 Wayland portal 待做
- [x] Linux 单文件托盘可执行（PyInstaller 已构建验证；Windows 由 CI/脚本打包）
- [x] Linux D-Bus 通知监听（`--notify-listen`）
- [x] XPT2046 触摸：4 点校准存 NVS、点按关闭通知（Web/串口触发）
- [x] 屏上触摸 UI：右上角 WiFi 设置按钮、状态菜单（IP/WS/时间）、WiFi 扫描列表 + 屏上键盘 + 连接进度/结果页、NTP 时间
- [x] Web 控制台亮/暗主题、API 文档页 `/api-docs`、设备地址配置与 `deskcast.json` 配置文件
- [x] Windows / Linux 单文件可执行发布到 GitHub Releases
- [ ] Windows 实机联调、WGC 抗遮挡、Wayland portal、Windows MSIX 通知
- [ ] 提示音（确认喇叭模块）、token、UDP 发现、24h 稳定性测试
- [ ] 屏上 WiFi：WPS 一键配网、5GHz 提示、时区设置

## 公开仓库约定

- 不提交：私有笔记、`include/secrets.h`（WiFi 凭据）、`.venv`、`.pio`、日志与构建产物（见 `.gitignore`）。
- 命名：目录/文件用语义名，不用 `m0/m1/m2` 之类的阶段编号。
- Python 使用包名绝对导入（`from deskcast_host.tiles import ...`），不用相对导入。

## 授权协议

本项目使用 [MIT License](LICENSE)。
