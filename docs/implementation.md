# DeskCast 实现说明（需求 → 实现 → 设计思路）

日期：2027-01-01 ｜ 对应需求：[requirements.md](requirements.md) ｜ 接线：[wiring.md](wiring.md) ｜ 开发/发布：[development.md](development.md)

本文说明：**为什么这样做**、**需求落在哪些代码里**、**当前完成度与验证结果**。

## 0. 当前状态快照（v0.2.3）

- 硬件：ESP32 30-pin + 3.5" 480×320 ILI9488 SPI TFT（14 pin 全接，含 XPT2046 触摸，独立 HSPI）；屏幕/背光/SPI 27MHz 已实测点亮（全屏填充 ~140ms）；触摸 4 点校准已实测并持久化到 NVS。
- 固件（`firmware/deskcast_device`，flash 71.9% / 1.875MB app 分区，版本 `v0.2.3`）：
  - 2.4G WiFi STA（NVS 配置；编译期默认值来自可选 `secrets.h`）
  - WebSocket 客户端 + 16×16 RGB565 瓦片直写（LovyanGFX，无整帧缓冲）
  - 中文通知浮层（`efontCN_16`，顶部 96px）：超时 / BOOT 短按关闭 → `notify_ack` + `refresh_rect`
  - SoftAP 配网门户（长按 BOOT 2.5s 或串口 `portal`）：`DeskCast-XXXX` / `http://192.168.4.1`，异步扫描 2.4G WiFi、保存 NVS、连上关 AP；连接失败只重试 STA
  - 设备 HTTP（STA）`GET /`、`GET/POST /config`（接收主机地址并重连 WS）、`POST /ota`（Update 库写入 OTA 分区后重启）
  - **触摸**（XPT2046，HSPI 1MHz）：Web/串口触发 4 点校准，参数存 NVS `deskcast/tcal`；点按关闭通知浮层
  - **屏上触摸 UI**：右上角常驻「WiFi 设置」按钮；状态菜单（WiFi/IP/主机 WS/NTP 时间/内存/校准）、2.4G WiFi 扫描列表、屏上密码键盘（5×10 按键）、连接进度与结果页；NTP 时间（UTC+8）
  - 串口调试命令：`status` / `portal` / `reboot` / `cal` / `time` / `tap <x> <y>`（模拟触摸）
- 主机端（`host/deskcast_host`，版本 `0.2.3`）：
  - FastAPI + WebSocket `/ws/device` + 内嵌 Web 控制台 `:8098`（唯一管理入口）
  - 源：测试画面 / 显示器区域（mss）/ **按窗口跟随抓屏**（X11 `xdotool`、Windows `pywin32`）
  - Web 控制台：**设备连接（ESP32 地址）**、设备状态、实时预览、显示器截图拖拽框选、**窗口下拉选择**、通知、日志、**OTA 上传**、**触摸校准**、**亮/暗主题**；独立 **API 文档页** `/api-docs`
  - 通知入口：`POST /api/notify`、CLI `notify`、Linux D-Bus 监听（`--notify-listen`）
  - 托盘模式（`pystray`，`--no-tray` 关闭）+ PyInstaller 单文件（Linux 已构建验证，Windows 由 CI 构建）
  - 配置文件 `deskcast.json`（当前执行目录，首次启动生成，保存 ESP32 地址与 fps）
  - 单元/接口测试 12 项通过；GitHub Actions CI（固件构建 + pytest + Linux/Windows 打包）
- 硬件/后续项：提示音（喇叭未接）、Wayland portal、Windows MSIX 通知、token 鉴权、UDP 发现、多设备切换 UI 见 §8。

## 1. 设计思路

### 1.1 定位：窗口/区域副屏 + 通知，而不是虚拟显示器

- 经典 ESP32 没有 USB-OTG（USB 口只是 CP2102 串口）也没有 PSRAM，无法做流畅的通用第二显示器；1080p 桌面缩到 480×320 文字也看不清。
- 实用形态：**把一个 480×320 的窗口/区域 1:1 投上来** + **通知浮层**。不做系统资源看板、不做语音/视频播放。

### 1.2 主机端抓帧 + 16×16 瓦片增量

- 屏的瓶颈：ILI9488 走 SPI 只支持 18-bit 色（3B/px），480×320 全帧 460,800B；27MHz 下约 136ms（实测 140ms，≈7fps）。
- 因此不传整帧/视频，只传变化的 16×16 瓦片（RGB565，512B/块）：
  - 静止画面零流量；打字/光标/时钟只发几块（几十~几百字节）；
  - 新连接发 600 块 keyframe（309KB，75 条 ≤4.1KB 消息，避免 ESP32 堆碎片）；
  - 整屏滚动受 SPI/WiFi 限制，属于“可读但非视频”的水平（实测约 126 tiles/s、65KB/s 持续增量）。
- 主机 `tiles.py::tile_diff` 对比前后帧；`build_msg` 打包。

### 1.3 WebSocket + 自定义协议

- 不兼容 VNC/RFB（要额外装服务端、无通知/控制面）；自定义协议小、可控。
- 单条 WebSocket 连接：文本帧 JSON（控制/通知/状态）+ 二进制帧瓦片。
- 主机发 `notify`，设备回 `notify_ack`；设备需要重画时发 `refresh_rect`。

### 1.4 每个平台的二进制都内置同一套 Web 管理台

- Windows / Linux / 未来平台：单文件可执行启动后都内置 HTTP 服务（默认 `:8098`），浏览器就是控制台；托盘只做快捷方式（打开控制台 / 退出）。
- 网页里完成全部管理：设备状态、显示器截图拖拽框选、窗口列表选择、通知测试/历史、日志、OTA 上传。新增平台只需替换抓屏/通知适配层。

### 1.5 通知浮层与投影共存

- 浮层固定占用顶部 96px（6 行瓦片，全宽）。
- 浮层期间设备跳过落在该区域的瓦片（不覆盖通知）；关闭（超时/BOOT）后发 `notify_ack` + `refresh_rect(0,0,480,96)`，主机立刻重发 180 块，画面恢复。
- 中文字体：LovyanGFX 内置 `efontCN_16`（只链接一个字体，标题用 1px 偏移双画做伪粗体），正文按像素宽度 UTF-8 换行。
- 固件随之增大到 ~1.3MB → 启用自定义分区表（`partitions.csv`，OTA 双 app 各 1.875MB）。

### 1.6 配网（按需按键触发）

- 配网只由**长按 BOOT 2.5s**（或串口 `portal`）触发；连接失败只每 10s 重试 STA，不自动开 AP。
- SoftAP `DeskCast-XXXX` → 手机连上访问 `192.168.4.1`（DNS 全劫持 + 未知路径 302 到首页）；扫描用 `WiFi.scanNetworks(true)` 异步 + 缓存，避免阻塞门户请求；保存 NVS → `WiFi.begin` → 15s 超时提示；连接成功关闭 AP、切回 STA、启动 WS + OTA HTTP。
- 两个无符号毫秒计时坑：在同一 `loop()` 迭代里先取 `now` 再在回调/串口处理里写时间戳，`now - ts` 下溢导致“立即超时”；统一改为直接 `millis() - ts`。

### 1.7 窗口抓取

- 窗口列表：Linux X11 用 `xdotool search/getwindowgeometry`（过滤空标题、过小窗口、重复几何）；Windows 用 `pywin32`（`EnumWindows`、可见、非最小化、带标题）。
- `WindowSource` 每次抓帧按窗口当前几何用 `mss` 抓屏并缩放到 480×320；窗口移动会跟随（最小化/关闭会报错并在状态里显示）。
- 这是“按窗口位置跟随抓取”，被遮挡时抓到的是上层窗口；WGC 抗遮挡抓取（Windows）与 Wayland portal 未纳入 v0.2.0，见 §8。

### 1.8 OTA

- 固件在 STA 连通后启动 `WebServer`（端口 80）：`GET /` 返回版本 JSON，`POST /ota` 用 `Update` 库写入备用 OTA 分区，成功后 `ESP.restart()`。
- 配网门户与设备 HTTP 共用 80 端口：`startPortal()` 先 `stopDeviceHttp()`；`closePortal()` 连上 WiFi 后重新 `startDeviceHttp()`。
- 主机 `POST /api/ota`（原始二进制 body）→ `Agent.flash_firmware()` 取在线设备 IP，按 multipart 转发到 `http://<device-ip>/ota`。
- 实测：v0.2.0 → 上传 v0.2.1-ota 镜像 → 设备重启后 hello 的 `fw` 变为 `v0.2.1-ota`。

### 1.9 通知来源（Linux 桌面）

- `dbus_notify.py` 子进程运行 `dbus-monitor --session "path='/org/freedesktop/Notifications',member='Notify'"`；
- 按行抓 4 个 `string`（app_name、app_icon、summary、body）并反转义，凑齐即转发（不等下一个 D-Bus 消息）；`--notify-listen` 开启；
- 在 `dbus-run-session` 私人总线上用假通知服务端到端验证过解析与转发。

### 1.10 托盘与单文件打包

- `__main__.py`：有桌面显示且 pystray 可用时启动托盘（Linux 设 `PYSTRAY_BACKEND=xorg` 避免依赖 AppIndicator；托盘失败自动回退为前台服务）；无显示/`--no-tray` 直接 uvicorn 前台。
- PyInstaller：`deskcast_main.py` 入口，`--add-data deskcast_host/web` 带入页面；`scripts/build_linux.sh` 已在本机构建并启动验证（`dist/deskcast-host`，`--no-tray` 启动 Web Console 正常）；Windows 用 `scripts/build_windows.ps1` / CI。

### 1.11 触摸（XPT2046）

- 触摸走独立 HSPI（SCLK=25、MOSI=26、MISO=34、CS=33，1MHz，IRQ 35 可选），不共用显示 VSPI（18/19/23），显示刷新不受影响。
- LovyanGFX `Touch_XPT2046` + `lcd.calibrateTouch()` 做 4 点校准；8 个 `uint16` 参数存 NVS `deskcast/tcal`，开机 `loadTouchCalibration()` 恢复，OTA 换 app 不丢（`erase_flash` 会清）。
- 校准入口：Web 控制台「触摸校准」→ `POST /api/device/calibrate` → `Agent.send_command("touch_cal")` → 设备 `{"type":"cmd","name":"touch_cal"}`；或串口 `cal`。校准完成后若 WS 在线发 `refresh_rect(0,0,480,320)` 恢复画面。
- 使用：主循环每 30ms 轮询 `lcd.getTouch()`，上升沿记录 `[TOUCH] tap x= y=`；有通知浮层时点击触发 `dismissToast("dismissed")`（`notify_ack` + 顶部 96px 刷新）。配网门户激活时暂停触摸轮询。
- 已知边界：`calibrateTouch()` 是阻塞式 4 点采样，校准期间主循环停转、WS/串口短暂无响应；点完自动恢复。

### 1.12 设备地址配置与配置文件（v0.2.2）

- **为什么需要**：ESP32 是 WebSocket 客户端，回连地址存在设备 NVS；换电脑/换 IP 后不该再让用户去手机上连配网热点。现在在主机端控制台「设备连接」里填 ESP32 的 IP 即可。
- **流程**：`POST /api/device/connect` → `Agent._normalize_device_address()` 校验地址 → 用 UDP 路由探测本机到设备的出口 IP（`_local_ip_for`）→ 请求设备 `POST http://<esp32>/config`，body `{"host": <本机IP>, "port": <监听端口>}` → 固件 `saveHostConfig()` 写 NVS `host/port`，置 `requestWsReconnect`；主循环断开旧 WS 后 `startWs()` 立即回连；主机 1s 内看到新 `hello`。
- **配置持久化**：`deskcast.json` 在当前执行目录生成（`settings.py::ensure_settings_file` 由 CLI 启动时调用），字段 `device_address`、`fps`；Web 修改设备地址/帧率时写回。迁移目录时带上该文件即可。设备离线且未连接时，OTA 也可退回使用已配置地址。
- **失败处理**：地址格式非法返回 400；设备不可达/不在同网段/HTTP 非 200 返回 502 并在日志里给出原因；不会覆盖已保存的地址（成功后才写入）。

### 1.13 Web 控制台主题与 API 文档（v0.2.2）

- 样式抽到 `web/style.css`，用 CSS 变量定义暗色/亮色两套配色；`web/theme.js` 在 `<head>` 同步执行，按 `localStorage.deskcast-theme` 或系统 `prefers-color-scheme` 设置 `<html data-theme>`，避免闪烁；控制台与 API 文档页共用。
- 新增 `web/api.html`（`/api-docs`）：侧栏目录 + 接口说明 + 可复制代码块，覆盖通知推送、投屏源、设备连接、设备控制、状态/日志、OTA、WebSocket 协议、设备 HTTP 与 Python/JS/命令行示例；控制台顶栏和通知面板都有入口。
- 所有页面纯静态内嵌，无外部 CDN 依赖，离线局域网可用。

### 1.14 屏上触摸 UI：状态、时间与 WiFi 切换（v0.2.3）

- **常驻入口**：`uiMode == UI_NONE && !toastActive && !portalActive` 时在右上角绘制 96×32 的「WiFi 设置」按钮（正好覆盖 6 列×2 行 = 12 块瓦片）；`handleTiles()` 通过 `uiTileBlocked()` 跳过该区域，避免被投影覆盖。通知浮层出现时隐藏，关闭（`dismissToast`）后重画。触摸命中区向四周外扩（x 356-479 / y 0-51），减轻电阻屏边缘误差。
- **状态菜单**（`UI_STATUS`）：显示 WiFi SSID/RSSI、IP、主机地址与 WS 状态、NTP 日期时间、固件/Heap/触摸校准状态；按钮「切换 WiFi」「触摸校准」「关闭返回」。
- **WiFi 扫描**（`UI_WIFI_LIST`）：**先停 WS/设备 HTTP 并断开 STA，再同步 `WiFi.scanNetworks(false, false, false, 150)`**（13 个 2.4G 信道约 2.9s），按 SSID 去重并按 RSSI 降序，最多 24 个；扫描完成后自动 `WiFi.begin()` 恢复已保存网络（WS 约 1-2s 重连），再按每页 6 行显示列表，支持刷新/翻页/手动输入 SSID；当前连接高亮「当前」。扫描期间整屏显示「正在扫描 2.4G WiFi…」，不响应列表点击。
  - 为什么不用异步扫描：ESP32 Arduino 2.x 在 STA 已连接 + WS 推流时，`scanNetworks(true)` 会拖到超过核心内部超时（`max_ms_per_chan * 20`）返回 `WIFI_SCAN_FAILED`，并导致 WS 掉线；断开后再扫是实测最稳的路径。
- **屏上键盘**（`UI_WIFI_PASS`）：5×10 按键（字母页 qwerty + 数字 + 常用符号；123/ABC 切符号页；Shift；空格；删除；确定；密码「显示/隐藏」），输入长度 SSID ≤32、密码 ≤63；手动输入 SSID 复用同一键盘（`uiKbForSsid`）。
  - **按键局部刷新**：敲键/空格/删除只重画文本框（约 5-15ms）；Shift/123 只重画变化的字符标签和两个控制按钮（约 50ms）；只有进入键盘时绘制一次整屏。`lcd.startWrite()/endWrite()` 批量 SPI 事务，圆角矩形改为直角矩形（实测不增加耗时，主要耗时是整屏 fillScreen 的 ~136ms）。
- **连接与结果**（`UI_WIFI_CONNECT` / `UI_WIFI_RESULT`）：`WiFi.begin()` 后每 15s 超时；状态页显示「已等待 N 秒」；成功后 `saveWifiConfig()` 只写 `ssid/pass` 到 NVS 并更新 `cfg`，结果页显示 IP/信号/时间/主机 WS 状态，5 秒自动或点「完成」返回；失败页可重试/换网络/关闭，关闭后自动重试旧网络配置。失败/取消不覆盖已保存 WiFi。
- **NTP**：每次 STA 连接成功调用 `configTime(8*3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org")`，`uiTimeText()` 用 `localtime_r` 显示日期时间；未同步显示「NTP 同步中...」。时区固定 UTC+8。
- **投影协调**：UI 打开期间所有瓦片在 `handleTiles()` 直接丢弃；关闭时若 WS 在线发 `refresh_rect(0,0,480,320)` 全屏重发并立即重画右上角按钮，否则立即 `WiFi.begin(cfg.ssid, cfg.pass)` 恢复旧网络；WS 断开期间显示空闲状态页（IP/主机/时间，每秒局部刷新）并保留右上角按钮。
- **通知**：UI 打开时 `handleText()` 对 `notify` 回 `notify_ack action=busy`，不打断当前界面。
- **触摸采样与响应优化**（v0.2.3 修复点击不灵敏/卡顿）：
  - `Touch_XPT2046` 使用 `cfg.pin_int = -1` 强制轮询：GPIO35 是输入专用且无内部上下拉，如果 T_IRQ 没接或接触不良，原驱动会在 IRQ 读到高电平时直接返回“无触摸”，导致时好时坏；轮询每次读 57 字节约 0.5ms，主循环每 15ms 采样一次（原 30ms）。
  - UI 绘制统一包进 `lcd.startWrite()/endWrite()`；键盘、结果页、空闲页等只刷新变化区域；退出 UI 请求全屏刷新。
  - 串口 `tap 100 240` 这类调试命令会打印 `[UI] redraw ... ms`（≥5ms 才打印），便于回归耗时。
- **调试**：串口 `tap x y` 走与真实触摸相同的 `handleTouchTap()`，`time` 打印当前时间/校准/UI 模式；用于无触摸条件下回归界面状态机。

## 2. 架构图

```
┌──────────────────── 主机（Windows / Linux，同一套 Python 代码）────────────────────┐
│  单文件可执行（PyInstaller；托盘 pystray / --no-tray 前台服务）                      │
│                                                                                    │
│  ┌──────────── 抓屏源 sources.py ─────────────┐  ┌──────── 通知入口 ────────────┐  │
│  │ PatternSource（内置测试画面）               │  │ POST /api/notify             │  │
│  │ RegionSource（mss 区域 480×320）            │  │ CLI: deskcast_host notify    │  │
│  │ WindowSource（xdotool / pywin32 + mss）     │  │ Linux D-Bus (--notify-listen)│  │
│  └──────────────────┬─────────────────────────┘  └──────────────┬──────────────┘  │
│                     │ PIL.Image 10fps                          │                     │
│                     ▼                                          │                     │
│           ┌────────────────────┐   变化瓦片    ┌───────────────┴─────────────┐      │
│           │ agent.py            │──────────────▶│ WebSocket /ws/device        │      │
│           │ producer + 瓦片差分  │◀──────────────│ hello/status/notify_ack     │      │
│           │ 通知历史 / 日志 ring │  refresh_rect │ refresh_rect                │      │
│           │ OTA 转发            │               └───────────────┬─────────────┘      │
│           └─────────┬──────────┘                               │                    │
│           ┌─────────┴──────────────────────────┐               │ HTTP :80 /ota     │
│           │ server.py (FastAPI) + web/index.html│               ▼                    │
│           │ Web 控制台 :8098（唯一管理入口）     │     ┌─────────────────┐          │
│           └────────────────────────────────────┘     │ 设备 HTTP(OTA)   │          │
└──────────────────────────────────────────────────────┴─────────────────┴──────────┘
                                    │ WiFi 2.4G LAN（WS: 瓦片 + JSON）
                                    ▼
┌──────────────────────────── ESP32 固件 deskcast_device ────────────────────────────┐
│  WiFi STA（NVS 配置 / 长按 BOOT 2.5s 开 SoftAP 配网 192.168.4.1）                   │
│  WebSocket client（Links2004，禁用客户端心跳，服务端 ping）                          │
│  handleTiles: 8B 头 → 16×16 RGB565 → lcd.pushImage（ILI9488, SPI 27MHz）            │
│  handleText : notify → efontCN_16 顶部浮层（96px）；dismiss → notify_ack+refresh_rect│
│  设备 HTTP :80：GET /（版本）/ GET|POST /config（主机地址）/ POST /ota（Update→重启） │
│  触摸：XPT2046 HSPI（25/26/33/34）+ 4 点校准 NVS；点按关通知 + 屏上 WiFi/状态 UI    │
│  UI：右上角 WiFi 设置按钮（跳过 12 块瓦片）/ 状态菜单 / WiFi 扫描+键盘 / NTP 时间    │
│  状态：每 5s 发 heap/rssi/rx_tiles/seq                                               │
└────────────────────────────────────────────────────────────────────────────────────┘
```

## 3. 代码结构

```
deskcast/
├── README.md / LICENSE (MIT) / CHANGELOG.md
├── .github/workflows/ci.yml    固件构建 + pytest + Linux/Windows 单文件打包
├── docs/
│   ├── requirements.md         需求设计（含验收标准、协议草案）
│   ├── implementation.md       本文：需求→实现、思路、状态
│   ├── development.md          开发/编译/烧录/发布/排查/交接指南
│   └── wiring.md               3.5" TFT ↔ ESP32 实测接线表
├── firmware/
│   ├── tft_bringup/            屏幕点亮诊断（ILI9488/ST7796 × invert 轮换）
│   └── deskcast_device/        设备固件（WiFi/瓦片/通知/触摸/屏上菜单/配网/OTA/地址配置）
│       ├── platformio.ini      espressif32@6.13.0, LovyanGFX, WebSockets, ArduinoJson
│       ├── partitions.csv      OTA 双 app 各 1.875MB
│       ├── include/secrets.example.h
│       └── src/main.cpp
└── host/
    ├── requirements.txt / requirements-dev.txt / deskcast_main.py
    ├── scripts/build_linux.sh / build_windows.ps1
    ├── deskcast_host/
    │   ├── __main__.py         CLI / 托盘 / --notify-listen
    │   ├── agent.py            帧生产、设备会话、瓦片发送、通知、OTA、日志
    │   ├── server.py           FastAPI 路由 + WebSocket
    │   ├── settings.py         deskcast.json 读取/写入
    │   ├── sources.py          Pattern/Region/Window + 显示器/窗口枚举/截屏
    │   ├── dbus_notify.py      Linux 桌面通知监听（dbus-monitor 解析）
    │   ├── pattern.py          内置测试画面
    │   ├── tiles.py            RGB565 / 16×16 差分 / rect_tiles / 打包
    │   └── web/                index.html 控制台 / api.html API 文档 / style.css / theme.js
    ├── tools/test_window.py    480×320 动画测试窗口
    └── tests/test_deskcast.py  12 项 pytest 单测/API 测试
```

## 4. 需求 → 实现对照

状态：✅ 已实现并验证 ｜ 🟡 部分实现 ｜ ⏳ 未纳入（见 §8）

### 设备端固件（D）

| 需求 | 实现位置 | 状态 / 说明 |
|---|---|---|
| D-01 配网 | `main.cpp`: `loadConfig/saveConfig`、`startPortal/closePortal`、`handlePortal*`；`WebServer`+`DNSServer`+`Preferences` | ✅ 长按 BOOT 2.5s（或 `portal`）开 AP；异步扫描/保存 NVS/连上关 AP；失败仅重试 STA；端到端实测 |
| D-02 发现/连接 | `setup/loop`、`startWs`、WiFi 重试 | 🟡 配置 IP 直连 + 断线重连 3s + STA 重试；UDP/mDNS 发现 ⏳ |
| D-03 投影渲染 | `handleTiles()` | ✅ 16×16 RGB565 → `pushImage`；RGB666 由 LovyanGFX 处理 |
| D-04 通知显示 | `handleText()` `showToast()` `dismissToast()` | ✅ 96px 浮层、中文、超时/BOOT、遮挡跳过 + `refresh_rect` |
| D-05 声音 | — | ⏳ 喇叭模块未接（硬件未到位） |
| D-06 页面 | `drawStatus()` | 🟡 WiFi/WS 状态页；设置/历史页 ⏳ |
| D-07 按键 | `loop()` BOOT 检测 | 🟡 短按关通知 ✅；长按 2.5s 配网 ✅；翻页/菜单 ⏳ |
| D-08 触摸 | `LGFX` 内 `Touch_XPT2046`（HSPI）；`loadTouchCalibration()`/`runTouchCalibration()`；`handleText()` `touch_cal`；主循环 30ms 轮询 `getTouch()` | ✅ 4 点校准 → NVS 持久化 → 重启加载实测；点按关闭通知浮层；配网时暂停 |
| D-12 屏上状态/WiFi 切换 | `uiDrawStatusMenu/drawWifiList/drawKeyboard/uiDrawConnecting/uiDrawResult`、`uiTick`、`handleTouchTap`、`saveWifiConfig`、`configTime` | ✅ 右上角按钮/状态菜单/扫描列表/键盘/连接进度/结果页/NTP 时间；串口 `tap` 模拟走通菜单、扫描 24 网络、键盘、关闭流程；`time` 输出 NTP 时间 |
| D-09 OTA | `setupDeviceHttpRoutes()`、`partitions.csv` | ✅ `/ota` + Update 库；双 app 分区；实测 v0.2.0→v0.2.1-ota 成功 |
| D-10 统计 | 5s `status` JSON | ✅ |
| D-11 可靠性 | WiFi 重试 / WS 重连 / 设备 HTTP 随 WiFi 启停 | 🟡 看门狗未加 |

### 主机端（H）与 Web 控制台（W）

| 需求 | 实现位置 | 状态 / 说明 |
|---|---|---|
| H-01 形态/托盘/单文件 | `__main__.py`、`deskcast_main.py`、`scripts/build_*` | ✅ Linux/Windows PyInstaller 单文件（CI 构建并附 Release）；托盘 pystray（`--no-tray` 可关）；`deskcast.json` 生成于执行目录 |
| H-02 Web 控制台 | `server.py` + `web/index.html` | ✅ 设备连接/状态/预览/显示器框选/窗口选择/通知/日志/OTA/触摸校准 |
| H-03 投屏源 | `sources.py`；`/api/source`、`/api/windows` | ✅ 测试画面、区域（mss）、窗口跟随（xdotool / pywin32）；Xvfb 实测窗口列举与窗口源；Wayland portal ⏳ |
| H-04 瓦片增量 | `tiles.py`、`agent.py::_send_loop` | ✅ keyframe/差分/8 块分批/强制刷新区域 |
| H-05 节拍 | `Agent.set_fps`、producer | ✅ 1–30fps |
| H-06 通知入口 | `/api/notify`、`notify` CLI、`dbus_notify.py` | ✅ API/CLI；Linux D-Bus（`--notify-listen`，私人总线实测）；Windows MSIX ⏳ |
| H-07 连接管理 | `agent.py::handle_device`、协议 | ✅ hello/status/notify_ack/refresh_rect；同 IP 旧会话自动清理 |
| H-08 安装/防火墙 | `development.md` 发布/排查章节 | 🟡 文档给出 netsh/ufw 提示；安装包 ⏳ |
| H-09 多设备 | `devices` 字典 | 🟡 服务端支持多会话；Web 暂展示第一台 |
| H-10 安全 | — | ⏳ token 鉴权未做（当前仅局域网） |
| H-11 设备地址配置 | `agent.py::configure_device`、固件 `POST /config`、`settings.py` | ✅ 控制台填 ESP32 IP → 推本机地址 → 设备重连；`deskcast.json` 持久化；端到端实测 |
| W-01~W-06 | `web/index.html` | ✅ 状态/预览/源/窗口/通知/日志/OTA/触摸校准；设置页 ⏳ |
| W-08 API 文档页 | `web/api.html`（`/api-docs`）、`server.py` | ✅ 通知推送/投屏/设备连接/OTA/WS 协议/示例，带复制按钮 |
| W-09 亮/暗主题 | `web/style.css`、`web/theme.js` | ✅ 顶栏切换、记忆偏好、默认跟随系统 |
| W-07 跨平台统一 Web 管理 | `server.py` 内嵌静态页 | ✅ 每个平台二进制启动同一控制台 |

### 协议（P）

| 需求 | 实现 | 状态 |
|---|---|---|
| P-01 WS 传输 | `/ws/device`；文本 JSON + 二进制瓦片 | ✅ |
| P-02 握手 | `hello`（含 `fw` 版本）+ `hello_ack` | ✅ |
| P-03 瓦片帧 | `tiles.py::build_msg` ↔ `handleTiles` | ✅ |
| P-04 通知 | `notify` + `notify_ack` | ✅ |
| P-05 控制 | `refresh_rect`；`{"type":"cmd","name":"touch_cal"}`；设备 HTTP `/config` 更新时间主机地址；OTA 走设备 HTTP `/ota` | 🟡 触摸校准/地址配置已用；亮度/翻页指令 ⏳ |
| P-06 发现 | — | ⏳ |
| P-07 版本化 | hello `proto:1` / `fw: v0.2.3` | 🟡 版本显示；不兼容拒绝 ⏳ |

## 5. 协议与 API 速查

### 5.1 WebSocket（`ws://<host>:8098/ws/device`）

设备 → 主机：

```json
{"type":"hello","proto":1,"fw":"v0.2.3","w":480,"h":320,"fmt":"rgb565","heap":237000,"rssi":-31,"ip":"192.168.1.50"}
{"type":"status","heap":239000,"rssi":-30,"rx_tiles":53000,"seq":755}
{"type":"notify_ack","id":"4d70aeb2","action":"shown"}
{"type":"notify_ack","id":"4d70aeb2","action":"timeout"}
{"type":"refresh_rect","x":0,"y":0,"w":480,"h":96}
```

主机 → 设备：

```json
{"type":"hello_ack","proto":1,"tile":16,"fps":10}
{"type":"notify","id":"4d70aeb2","app":"DeskCast","title":"测试通知","body":"…","priority":"high","sound":"ding","ttl":4000}
{"type":"cmd","name":"touch_cal"}
```

二进制瓦片帧（小端）：

```
u8 type=0x01 | u8 fmt=0(RGB565) | u16 seq | u16 count | u8 tile_size=16 | u8 reserved=0
count × { u16 tile_index | u8[512] RGB565 }      // tile_index = row*30 + col
```

### 5.2 HTTP API（主机，Web 控制台使用）

| 方法 | 路径 | 用途 |
|---|---|---|
| GET | `/` | Web 控制台页面 |
| GET | `/api-docs` | 独立 API 文档页（/style.css、/theme.js 为共享静态资源） |
| GET | `/api/status` | 设备列表/状态、当前源（region/window）、最近通知 |
| GET | `/api/monitors` | 列出显示器 |
| GET | `/api/windows` | 列出可见窗口（X11 xdotool / Windows pywin32） |
| GET | `/api/screenshot?monitor=1&max_width=960` | 显示器截图（PNG） |
| GET | `/api/preview` | 当前 480×320 输出预览（JPEG） |
| POST | `/api/source` | `{mode:"pattern"}` / `{mode:"region",monitor,left,top,width,height,fps}` / `{mode:"window",window_id,title,fps}` |
| POST | `/api/notify` | `{title,body,app,priority,sound,ttl}` |
| GET | `/api/notifications` | 通知历史（最近 50） |
| GET | `/api/logs` | 内存日志（最近 200） |
| POST | `/api/device/calibrate` | 下发 `{"type":"cmd","name":"touch_cal"}`，设备进入 4 点触摸校准 |
| GET | `/api/settings` | 当前保存的设备地址、监听端口、配置文件路径 |
| POST | `/api/device/connect` | `{address:"192.168.1.50"}` → 调设备 `POST /config` 下发本机地址并持久化 |
| POST | `/api/ota` | 原始二进制固件 body → 转发设备 `POST http://<ip>/ota` |

### 5.3 设备 HTTP（STA 局域网）

| 方法 | 路径 | 用途 |
|---|---|---|
| GET | `/` | `{"device":"DeskCast","fw":"v0.2.3"}` |
| GET | `/config` | 设备当前保存的主机地址/端口、名字、设备 IP |
| POST | `/config` | `{"host":"192.168.1.20","port":8098}` → 保存 NVS 并重连 WS |
| POST | `/ota` | multipart 固件上传（Update → 重启） |

配网门户（仅 SoftAP 激活时 `192.168.4.1`）：`GET /`、`/scan`、`/config`、`/status`、`POST /save`。

## 6. 运行 / 构建 / 测试

```bash
# 固件：编译 / 烧录
export PLATFORMIO_CORE_DIR=~/.platformio
cd firmware/deskcast_device && pio run && pio run -t upload

# 主机端：源码运行（真实桌面默认起托盘；无桌面用 --no-tray）
cd host
DISPLAY=:99 .venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098

# 测试
.venv/bin/python -m pytest -q tests/test_deskcast.py

# 单文件打包（Linux）
scripts/build_linux.sh        # -> dist/deskcast-host

# CLI 通知
.venv/bin/python -m deskcast_host notify "构建完成" "耗时 42s"
```

## 7. 验证记录（2027-01-01）

- 屏幕点亮：重接跳线后 `tft_bringup` / `deskcast_device` 正常显示（全屏填充 140ms@27MHz）。
- 瓦片投影：keyframe 600 块（309,000B）完成；持续增量约 126 tiles/s、65KB/s；设备 heap ~238KB 稳定。
- 区域抓屏：Xvfb 上 480×320 Tk 窗口，`/api/preview` 抓到窗口画面。
- 窗口源：`/api/windows` 列出窗口（含 `DeskCast Capture Test 480×320 @80,80`）；`POST /api/source mode=window` 后 `/api/preview` 抓到窗口画面（~14.8KB JPEG）。
- 通知：`notify` JSON → 串口 `toast shown` → 超时 `toast dismissed (timeout)` → 主机收到 `notify_ack` 与 `refresh_rect (0,0,480,96) -> 180 块`。
- 配网：另一台 Linux 连入 `DeskCast-XXXX` 拿 192.168.4.2；`/config`、`/scan`（24 个网络）、`/status` 正常；`POST /save` 后 `[PORTAL] WiFi OK` → `[PORTAL] AP closed` → `WS connected`，主机收到 hello。
- OTA：`POST /api/ota`（1,352,464B）→ 设备 `[OTA] received ... upload ok, restarting` → 重启后 hello `fw=v0.2.1-ota`，主机自动重连。
- 触摸（v0.2.1）：Web 触发「触摸校准」→ 主机日志 `指令 touch_cal -> 1 台设备` → 屏幕点完 4 点 → 设备请求全屏刷新（`refresh_rect (0,0,480,320) -> 600 块`）；复位后串口 `[TOUCH] calibration loaded from NVS`，3s 内重连 WS，说明校准参数已写入 NVS 并在重启后加载。
- 设备地址配置（v0.2.2）：控制台 `POST /api/device/connect {"address":"<esp32-ip>"}` → 设备返回 `{"ok":true,"fw":"v0.2.2","host":"<主机IP>","port":8098}`；设备断开旧会话并在 ~1s 内以新会话 hello 重连；`deskcast.json` 写入 `device_address` 与 `fps`。
- 配置文件（v0.2.2）：在空目录启动主机端后生成 `deskcast.json`（`{"device_address":"","fps":10}`），启动日志打印配置文件路径。
- 屏上触摸 UI（v0.2.3）：串口模拟触摸 `tap 420 16` → `[UI] open status menu`（redraw 271-272ms）；`tap 100 240` → `[UI] WiFi scan started` → `raw=49 networks=24 (2922 ms)`（连接状态下同步扫描）→ 自动恢复 WiFi，约 0.5-1.7s 后 WS 重连；`tap 272 300`（手动输入）→ 键盘整屏 213-221ms；敲键/删除/空格 5-15ms；Shift/123 切换 48-49ms；取消/返回/关闭正常，退出后全屏刷新。完整连接路径：手动输入 SSID → 密码 → `[UI] WiFi connect`（连接页 262ms）→ `[UI] WiFi connected ... ip=...`（结果页）→ 约 5s 自动 `[UI] closed` → 主机收到 `refresh_rect (0,0,480,320) -> 600 块`；`time` 输出 `2027-01-01 20:06:44`（NTP 已同步），`touch=1`，ui=0。
- Linux 通知监听：`dbus-run-session` 私人总线上假 `org.freedesktop.Notifications` 服务 `Notify("TestApp","测试标题","测试正文")` → agent 收到通知。
- 打包/服务：`dist/deskcast-host --no-tray --port 8099` 启动，`/api/status` 返回 `0.2.0`，`/` 返回控制台页面。
- 单测：`pytest -q host/tests/test_deskcast.py` → **12 passed**（含 `/api-docs`、`/style.css`、`/theme.js`、设备地址校验与配置持久化）。
- 踩坑：portal 毫秒计时下溢（改用 `millis() - ts`）；同步 `scanNetworks()` 阻塞门户（改异步+缓存）；Links2004 客户端心跳 ~3s 掉线（去心跳）；`deviceHttp` 忘记 `handleClient()`（已补）；PlatformIO 9.x 工具链过大（固定 6.13.0）；串口被其他程序占用。

## 8. 已知限制 / 未纳入 v0.2.3

| 项 | 说明 |
|---|---|
| 提示音（D-05） | 喇叭模块未接、型号未确认；`sound` 字段已预留 |
| 窗口遮挡抓取 | 当前按窗口几何 + mss 抓屏，窗口被遮挡时显示上层内容；Windows WGC（pywgc）抗遮挡与 Wayland portal 未做 |
| Windows 实机验证 | 代码路径已写（pywin32 列窗、mss、托盘、PyInstaller），本机为 Linux，由 GitHub Actions Windows runner 构建；未在真实 Windows 桌面联调 |
| Windows 系统通知 | MSIX + `userNotificationListener` 受限能力方案未做（API/CLI/Linux D-Bus 可用） |
| token 鉴权（H-10） | 尚未实现，默认仅限局域网 |
| 发现（P-06） | 需要手动填主机 IP（配网页面/`secrets.h`） |
| 多设备 UI（H-09） | 服务端支持多会话，Web 只展示第一台 |
| 设备端设置/翻页、看门狗 | 未做（BOOT 短按关通知、长按配网已做） |
| 设置页（W-04） | fps/源/通知/OTA 已可调；token/亮度/设备名等设置项未做 |
| 屏上 WiFi（D-12） | 仅 2.4G；NTP 固定 UTC+8；无 WPS；WiFi 列表最多 24 个、每页 6 个；WPA3/企业认证不支持；屏上键盘为 ASCII；投影/通知与 UI 同屏时通知回 busy；进入列表扫描会断开 STA 约 3s（完成后自动恢复已保存网络） |

## 9. 后续计划

1. 喇叭硬件接入后补提示音；
2. Windows 实机联调（pywin32 窗口抓取、托盘、打包 exe）、可选 WGC 抗遮挡；
3. Wayland portal 抓屏、Windows MSIX 系统通知；
4. token 鉴权、UDP/mDNS 发现、多设备切换 UI、设置页、24h 稳定性测试。

## 10. 仓库与代码约定

- 授权协议：MIT（`LICENSE`）。
- 公开仓库不提交：私有笔记、`include/secrets.h`、`.venv`、`.pio`、`host/build|dist`、日志、`esp32-probe/` 本机备份（见 `.gitignore`）。
- 命名：目录/文件用功能语义名（`tft_bringup`、`deskcast_device`、`deskcast_host`）。
- Python 导入：全部放文件顶部，使用包名绝对导入（`from deskcast_host.tiles import ...`）。
- 注释：协议字段、瓦片/浮层/触摸/屏上 UI/配网/OTA/设备地址配置关键流程均有注释；功能变化同步更新本文与 `requirements.md`、`development.md`、`CHANGELOG.md`。
