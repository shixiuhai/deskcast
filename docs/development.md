# DeskCast 开发与发布指南

面向接手项目的开发者：环境搭建、代码地图、怎么改/加功能、怎么编译烧录、怎么运行和发布、常见故障、交接清单。
配套文档：[需求](requirements.md) ｜ [实现说明](implementation.md) ｜ [接线](wiring.md)。

---

## 1. 仓库地图：每块代码干什么、改哪里

```
deskcast/
├── docs/                         需求 / 实现 / 开发指南 / 接线
├── firmware/
│   ├── tft_bringup/              屏幕点亮诊断固件（轮换 4 种面板配置）
│   │   └── src/main.cpp
│   └── deskcast_device/          正式设备固件（WiFi + 瓦片 + 通知 + 触摸 + 配网/OTA）
│       ├── platformio.ini
│       ├── include/secrets.h     WiFi/主机地址（本地生成，不进 git）
│       └── src/main.cpp
└── host/
    ├── requirements.txt          Python 依赖
    ├── deskcast_host/
    │   ├── __init__.py           版本号 __version__
    │   ├── __main__.py           CLI 入口（起服务 / notify 子命令 / 首次生成 deskcast.json）
    │   ├── agent.py              核心：帧生产、设备会话、瓦片发送、通知、日志、设备地址配置
    │   ├── server.py             FastAPI 路由 + WebSocket + 页面/静态资源
    │   ├── settings.py           deskcast.json 读写（当前执行目录）
    │   ├── sources.py            抓屏源（测试画面 / 区域抓屏 / 截屏 / 显示器列表）
    │   ├── pattern.py            内置测试画面
    │   ├── tiles.py              瓦片协议（16×16、RGB565、打包）
    │   └── web/                  index.html 控制台 / api.html API 文档 / style.css / theme.js
    └── tools/test_window.py      480×320 动画测试窗口（验证区域抓屏）
```

### 1.1 固件 `firmware/deskcast_device/src/main.cpp`

按顺序分成几块，改对应位置即可：

| 区块 | 作用 | 常见修改 |
|---|---|---|
| 顶部常量 | 引脚（SCK18/MOSI23/MISO19/CS4/DC16/RST17/BL32）、SPI 频率 27MHz、屏幕 480×320、TOAST_H=96、浮层颜色 | 换引脚/换 SPI 频率（可试 40MHz，杜邦线要短）/改浮层高度 |
| `class LGFX` | LovyanGFX 的 ILI9488 配置（SPI DMA、rotation、color depth） | 换屏型号时改 Panel 类；invert/rgb_order 看实际显示 |
| `tileBuf`/计数器/浮层状态 | 接收缓冲与 toast 文本缓存 | 增大 toast 文本缓存需看剩余 RAM（当前 heap ~238KB 空闲） |
| `drawStatus()` | 启动时 WiFi/WS 状态页 | 改启动提示 |
| `utf8Next/takeLine/showToast/dismissToast` | 中文通知浮层的换行、绘制、关闭与刷新请求 | 浮层布局/颜色/字体（只链接了 `efontCN_16`，换字号要重看 Flash 占比） |
| `handleTiles()` | 解析二进制瓦片帧并 `pushImage`；浮层显示时跳过顶部 96px | 协议字段改这里时必须同步改 `host/deskcast_host/tiles.py` 与 `docs/implementation.md §5` |
| `handleText()` / `wsEvent()` | 解析 `notify` JSON、hello、状态上报、重连 | 新增 JSON 消息时在这里加分支，并在 `agent.py::handle_device` 处理 |
| `setup()/loop()` | WiFi 连接/重试、WS 连接、BOOT 键、toast 超时、5s 状态上报 | 改重连间隔、状态上报周期 |

**注意**：固件链接了 `efontCN_16` 中文字体，已启用自定义分区表（`firmware/deskcast_device/partitions.csv`，OTA 双 app 各 1.875MB）；当前占 71.9%，新增功能前先看 `pio run` 的 Flash 占比。

### 1.2 固件 `firmware/tft_bringup/src/main.cpp`

屏幕点亮诊断固件：上电每 4 秒轮换 `ILI9488(invert=0/1)`、`ST7796(invert=0/1)`（红/绿/蓝/黄底 + 大字），按 BOOT 立即切换。换屏或屏幕不亮时先刷它确认面板配置，再改 `deskcast_device` 的 `LGFX` 类。

### 1.3 主机端 `host/deskcast_host/`

| 文件 | 作用 | 修改要点 |
|---|---|---|
| `tiles.py` | 屏幕尺寸 W/H、TILE=16、`to565`、`tile_diff`、`build_msg` | 改瓦片尺寸/像素格式时，必须同步固件 `handleTiles` 与协议文档 |
| `pattern.py` | 测试画面（时钟/伪终端/色条/移动块），用 Pillow 画 | 想加新测试元素改 `make_pattern_frame()` |
| `sources.py` | `PatternSource`、`RegionSource`（mss 区域抓屏 + 缩放）、`WindowSource`（跟随窗口几何 + mss）、`list_monitors()`、`list_windows()`、`screenshot_png()` | **新增抓屏源**：实现 `grab() -> PIL.Image` 和 `close()`；在 `Agent.set_source()` 加分支；`server.py /api/source` 放行；`web/index.html` 加选项。窗口枚举：Linux X11 用 xdotool，Windows 用 pywin32；Wayland portal 可另加类 |
| `dbus_notify.py` | Linux 桌面通知监听：起 `dbus-monitor` 子进程抓 `Notify`，解析 app/title/body 后转发 agent | 改过滤条件/解析（`parse_dbus_monitor_block` 有单测）；用 `--notify-listen` 开启 |
| `deskcast_main.py` + `scripts/build_*` | PyInstaller 入口与 Linux/Windows 单文件打包脚本 | 打包命令改动同步 `scripts/`、`.github/workflows/ci.yml` 与发布说明 |
| `agent.py` | `Agent`：`_producer_loop` 产帧；`handle_device` 收设备 JSON；`_send_loop` keyframe+差分发送；`send_notify`；`refresh_rect` 强制重发；`status()` | 新增协议消息 → 在 `handle_device` 的 `if t == ...` 分支加；新增状态字段 → `status()` 加 |
| `server.py` | FastAPI：`/`、`/ws/device`、`/api/status|monitors|screenshot|preview|source|notify|notifications|logs` | 新增接口：加路由函数，返回 JSON；Web 页面在 `web/index.html` 调用 |
| `web/index.html` | Web 控制台：顶部状态 pill、投屏源（显示器截图 + 拖拽框选 + 预览）、通知表单/历史、日志。原生 JS，无打包 | 改完刷新浏览器（强刷）。所有请求走 `/api/*`；不要在页面里写死主机 IP |
| `__main__.py` | CLI：`python -m deskcast_host [--host --port --fps --notify-listen --no-tray]`；`notify` 子命令；桌面托盘（pystray） | 新增子命令按 `_notify_cli` 模式加；托盘菜单位于 `_run_with_tray()`，Linux 用 `PYSTRAY_BACKEND=xorg`，失败自动回退前台服务 |
| `tools/test_window.py` | 480×320 动画 Tk 窗口，验证区域/窗口抓屏 | 需要 `DISPLAY`（无桌面用 Xvfb） |
| `tests/test_deskcast.py` | pytest 单元/API 测试（12 项：瓦片协议、RGB565、通知、D-Bus 解析、HTTP API、设备地址配置/配置文件等） | 改动协议/API 时同步补测试 |

---

## 2. 环境搭建（一次性）

### 2.1 主机端 Python

要求 Linux / Windows，Python 3.10+（当前在 Ubuntu 22.04 / Python 3.10.12 上运行）。

```bash
cd host
python3 -m venv --system-site-packages .venv     # 复用系统里的 fastapi/uvicorn/PIL/numpy
.venv/bin/pip install -r requirements.txt        # 主要装 mss（本机已装）
# 干净机器上可直接：python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
```

依赖：`fastapi uvicorn websockets pillow numpy mss`（可选后续：`pystray`、`pyinstaller`、Linux 通知监听用 dbus 库、Windows 抓窗用 pywgc / windows-capture）。

### 2.2 固件工具链（PlatformIO）

```bash
python3 -m venv ~/.venvs/pio
~/.venvs/pio/bin/pip install platformio
export PLATFORMIO_CORE_DIR=~/.platformio
~/.venvs/pio/bin/pio --version     # 本机实测 6.2.0
```

`platformio.ini` 里 **固定 `platform = espressif32@6.13.0`**（Arduino core 2.x）。首次编译会下载工具链/框架（约 500–700MB，几分钟）。不要把平台升到 9.0.0：会额外拉 RISC-V 工具链（>1GB）且容易断流（见 §7）。

### 2.3 WiFi / 主机地址配置（`secrets.h`，不进 git）

```bash
cd firmware/deskcast_device/include
cat > secrets.h <<'EOF'
#pragma once
#define WIFI_SSID "你的2.4G WiFi名"
#define WIFI_PASS "WiFi密码"
#define HOST_IP   "192.168.1.100"   // 运行主机端的电脑 IP（和 ESP32 同一局域网）
#define HOST_PORT 8098
EOF
chmod 600 secrets.h
```

ESP32 只支持 2.4GHz WiFi；PC 和 ESP32 必须在同一可互相访问的局域网（路由器不要开客户端隔离）。主机建议 DHCP 保留 IP。

配网：**长按 BOOT 2.5 秒** 开启 SoftAP `DeskCast-xxxx`，手机连上后访问 `http://192.168.4.1`，选择 2.4G WiFi 并填写主机 IP/端口；保存后设备连上 WiFi 会自动关闭热点（连接失败只重试 STA，不会自动开 AP；再长按 BOOT 可重新进入配网）。`secrets.h` 只是编译期默认值（NVS 配置优先）。

### 2.4 固件分区（已启用）

`firmware/deskcast_device/partitions.csv` 已启用，并在 `platformio.ini` 里通过 `board_build.partitions = partitions.csv` 引用：

```csv
# Name,   Type, SubType, Offset,   Size
nvs,      data, nvs,     0x9000,   0x5000
otadata,  data, ota,     0xe000,   0x2000
app0,     app,  ota_0,   0x10000,  0x1E0000
app1,     app,  ota_1,   0x1F0000, 0x1E0000
```

（4MB Flash；app 各 1.875MB。当前固件占 71.9%。改分区后首次需要 USB 重新烧录 bootloader/分区表/app。）

---

## 3. 固件：编译、烧录、调试

### 3.1 编译 & 烧录

```bash
# 如果 /dev/ttyUSB0 被其他程序占用（fuser -v /dev/ttyUSB0 可查），先停掉该程序
fuser -v /dev/ttyUSB0 2>&1 || true       # 正常应无占用

export PLATFORMIO_CORE_DIR=~/.platformio
cd firmware/deskcast_device
~/.venvs/pio/bin/pio run              # 编译；产物 .pio/build/esp32dev/firmware.bin
~/.venvs/pio/bin/pio run -t upload    # 烧录（CP2102 自动复位，约 15–30s）
```

串口日志（115200，8N1）：

```bash
~/.venvs/pio/bin/pio device monitor -b 115200     # Ctrl+C 退出（会占用串口）
# 或临时用 Python/pyserial 读（参考本文 §5 的验证方法）
```

上电后串口会打印 `[DEV] WiFi OK ip=...`、`WS connected`、`BIN ...`、`toast shown` 等；设备 IP 由路由器 DHCP 分配（串口日志/路由器里可看）。

串口调试命令（发一行文本）：`status` 打印状态；`portal` 打开配网 SoftAP（等同长按 BOOT 2.5s）；`cal` 进入触摸 4 点校准（等同 Web「触摸校准」/ 屏上状态菜单）；`time` 打印 NTP 时间/触摸校准/UI 模式；`tap <x> <y>` 模拟触摸点击（走真实 `handleTouchTap`，用于回归屏上 UI）；`reboot` 重启。

设备 HTTP（STA 模式 80 端口）：`GET /` 版本；`GET /config` 当前主机地址/端口；`POST /config` `{"host":"<主机IP>","port":8098}` 保存 NVS 并立即重连 WS（控制台「设备连接」或 `POST /api/device/connect` 会自动调用）；`POST /ota` 固件上传。

### 3.2 点亮诊断（换屏/不显示时）

```bash
cd firmware/tft_bringup
~/.venvs/pio/bin/pio run -t upload
```

看屏幕出现哪一轮：红（ILI9488 inv0）/绿（ILI9488 inv1）/蓝（ST7796 inv0）/黄（ST7796 inv1），据此改 `deskcast_device/src/main.cpp` 的 `LGFX` 类。接线问题排查见 [wiring.md](wiring.md)（RESET→TX2、DC→RX2、SDI→D23、SDO→D19 最容易错）。

### 3.3 固件更新流程（日常）

1. 修改 `deskcast_device/src/main.cpp`（或 `platformio.ini` 依赖）。
2. `pio run` 看 Flash 占比（**不要超过 100%**；当前 71.9%，空间不够先看 §2.4）。
3. `pio run -t upload`。
4. 串口/主机日志确认：`WiFi OK` → `WS connected` → `keyframe` → 画面更新；发一条通知确认浮层。
5. 改了触摸相关代码时，Web 触发「触摸校准」或串口 `cal` 点完 4 点，确认串口 `[TOUCH] calibration saved`，再点屏幕看 `[TOUCH] tap x= y=`。
6. 同步更新 `docs/implementation.md` 和协议章节（若改了协议）。

**协议同步规则**：`tiles.py build_msg` ↔ `main.cpp handleTiles` 是一对；JSON 消息（`notify`/`refresh_rect`/`notify_ack` 等）两边都要加分支；字段变更写进 `docs/implementation.md §5`。

---

## 4. 主机端：运行、调试、加功能

### 4.1 启动 / 停止（Linux 主机）

```bash
cd host
fuser -k -n tcp 8098 2>/dev/null || true                 # 停旧进程
nohup .venv/bin/python -m deskcast_host --host 0.0.0.0 --port 8098 --fps 10 > agent.log 2>&1 &
tail -f agent.log
```

- 真实桌面 Linux：直接运行即可（使用当前桌面 `DISPLAY`，默认起托盘图标：打开 Web 控制台 / 退出）。
- 无桌面 Linux（服务器/CI）：加 `--no-tray`（不开托盘），需要抓屏时先起虚拟显示并在命令前加 `DISPLAY`，例如 `Xvfb :99 -screen 0 1440x900x24 +extension GLX +render -noreset >/dev/null 2>&1 &`，然后 `DISPLAY=:99 ... --no-tray`。
- 典型后台启动：`nohup .venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098 --fps 10 > agent.log 2>&1 &`
- 浏览器（同局域网手机/电脑）：`http://<主机IP>:8098/`。
- 设备固件会自动重连（3s 间隔）；主机重启后设备约 3–5 秒重连并发 keyframe。

### 4.2 测试画面 vs 区域抓屏

```bash
# 切回测试画面
curl -s -X POST http://127.0.0.1:8098/api/source -H 'Content-Type: application/json' -d '{"mode":"pattern"}'

# Xvfb 上开测试窗口，然后投它的 480×320 区域（窗口在 80,80）
DISPLAY=:99 .venv/bin/python tools/test_window.py &
curl -s -X POST http://127.0.0.1:8098/api/source -H 'Content-Type: application/json' \
  -d '{"mode":"region","monitor":1,"left":80,"top":80,"width":480,"height":320,"fps":10}'
curl -s -o /tmp/preview.jpg http://127.0.0.1:8098/api/preview   # 看当前输出
```

Web 控制台里：选显示器 → 截图 → 鼠标拖拽框选 → 点「应用投屏」，等价于上面 curl。

按窗口投屏（Web 控制台里选窗口下拉，或 curl）：

```bash
curl -s http://127.0.0.1:8098/api/windows                       # 列出可见窗口（X11 需 DISPLAY/xdotool）
curl -s -X POST http://127.0.0.1:8098/api/source -H 'Content-Type: application/json' \
  -d '{"mode":"window","window_id":"<id>","title":"<标题>","fps":10}'
```

### 4.3 发通知与 OTA

```bash
.venv/bin/python -m deskcast_host notify "构建完成" "耗时 42s" --priority normal --sound ding
# 或
curl -s -X POST http://127.0.0.1:8098/api/notify -H 'Content-Type: application/json' \
  -d '{"app":"DeskCast","title":"测试通知","body":"中文正文","priority":"high","ttl":4000}'
```

设备端浮层显示后回 `notify_ack shown`；超时/BOOT/触摸关闭回 `timeout/dismissed` 并发 `refresh_rect (0,0,480,96)`，主机自动补发 180 块瓦片。

屏上触摸 UI（v0.2.3）：

- 投影/空闲状态页右上角常驻「WiFi 设置」按钮（96×32，覆盖 12 块瓦片，`handleTiles` 跳过该区域）；点它打开状态菜单。
- 状态菜单：WiFi/SSID/RSSI、IP、主机:端口 + WS 状态、NTP 日期时间、固件/内存/触摸校准状态；按钮「切换 WiFi」「触摸校准」「关闭返回」。
- 切换 WiFi：进入列表先停 WS/HTTP 并断开 STA，同步扫描 2.4G（约 2.9s，扫描中整屏显示提示），完成后自动恢复已保存网络（WS 1-2s 重连）并显示去重/按信号排序的列表（每页 6 个）→ 选网络 → 屏上 5×10 键盘输密码（123/ABC、Shift、显示/隐藏、空格、删除、确定）或「手动输入」SSID → 连接页显示已等待秒数（15s 超时）→ 成功页显示 IP/信号/时间/WS 状态，5s 自动或点「完成」返回；失败页可重试/换网络/关闭，关闭后自动重试旧网络。
- 非触摸回归（串口）：
  ```text
  tap 420 16      # 打开状态菜单
  tap 100 240     # 切换 WiFi -> 开始扫描
  tap 272 300     # 手动输入 -> 键盘
  tap 24 90       # 输入 q
  tap 445 290     # 确定 -> 密码页
  tap 35 290      # 取消 -> 列表
  tap 400 300     # 返回 -> 关闭 UI，WS 全屏刷新
  time            # 查看 NTP 时间 / touch / ui 模式
  ```
- 时区固定 UTC+8，NTP 服务器 `ntp.aliyun.com` / `cn.pool.ntp.org` / `pool.ntp.org`；未同步显示「NTP 同步中...」。
- 触摸与绘制优化：XPT2046 强制轮询（`pin_int=-1`，T_IRQ 可不接）、每 15ms 采样；UI 用 `startWrite/endWrite` 批量事务、键盘按键局部刷新（敲键 5-15ms、Shift/123 ~50ms）、整屏切换 ~220-270ms；列表扫描阻塞约 2.9s（先画“正在扫描”）。

设备地址配置（v0.2.2）：

```bash
curl -s -X POST http://127.0.0.1:8098/api/device/connect \
  -H 'Content-Type: application/json' -d '{"address":"192.168.1.50"}'
# 返回 {"ok":true,"address":"...","host":"<主机LAN IP>","port":8098,"device":{...}}
```

控制台「设备连接」面板做同样的事：填 ESP32 的 IP → 点「连接 / 应用」→ 主机调设备 `POST /config` → 设备保存 NVS 并立即重连；成功后地址写入当前执行目录的 `deskcast.json`（连同 fps）。控制台右上角「API 文档」打开 `/api-docs`，支持亮/暗主题切换（偏好存浏览器 localStorage）。

Linux 桌面通知监听：启动时加 `--notify-listen`（依赖 `dbus-monitor` 与会话总线；无会话总线时自动跳过）。

OTA 升级：

```bash
# 编译出固件 .bin 后，通过 Web 控制台的「固件 OTA」上传，或：
curl -s -X POST http://127.0.0.1:8098/api/ota -H 'Content-Type: application/octet-stream' \
  --data-binary @firmware/deskcast_device/.pio/build/esp32dev/firmware.bin
```

设备串口会打印 `[OTA] start/received/upload ok, restarting`，重启后 hello 的 `fw` 变为新版本。**注意**：USB `pio run -t upload` 写入 app0（ota_0），而 OTA 会切到另一个 app 分区；如果之后 USB 烧录后设备仍启动旧固件，先 `esptool.py --port /dev/ttyUSB0 erase_flash` 再烧（或擦除 otadata 0xe000 段）。

### 4.4 修改/扩展代码

- **加一个新 API**：`server.py` 加路由 → `web/index.html` 里 `api()` 调用 → 浏览器强刷。
- **加一个抓屏源**：`sources.py` 实现 `grab()`/`close()` → `Agent.set_source()` 加分支 → `server.py /api/source` 放行 → Web 控制台加选项。Windows WGC（pywgc）与 X11 窗口列表就是按这个方式接进来。
- **改测试画面**：`pattern.py::make_pattern_frame()`，无需重编译；重启 host 进程即可。
- **改主机端后**：重启 host 进程（`fuser -k -n tcp 8098` 再按 §4.1 启动）→ 浏览器强刷 → 跑 `pytest` 并手动回归 §5 + 串口日志。

---

## 5. 测试与验证清单

自动化测试：

```bash
cd host
.venv/bin/python -m pytest -q tests/test_deskcast.py      # 12 项单测/API（当前全部通过）
# 固件编译检查
pio run -d firmware/deskcast_device && pio run -d firmware/tft_bringup
```

手工/端到端：

1. 屏幕：`/api/source` 切 pattern → 小屏出现时钟测试画面；`/api/preview` 为 480×320 JPEG。
2. 区域/窗口抓屏：`tools/test_window.py` 在 Xvfb（如 :99）打开后，`/api/windows` 能看到它；POST region/window → `/api/preview` 抓到窗口画面；改用带实时变化的窗口看瓦片增量（host 日志/状态里 tiles_s、bytes_s > 0）。
3. 通知：发一条带中文的 high 优先级通知 → 屏幕顶部 96px 浮层（`DeskCast` + 标题 + 正文两行）；4s 后自动消失、画面恢复（主机日志 `refresh_rect ... -> 180 块`）；再发一条按 BOOT 立即关闭。
4. 触摸：Web 点「触摸校准」或串口发 `cal` → 按屏幕提示点完 4 点 → 串口 `[TOUCH] calibration saved: ...`、画面恢复；复位后串口 `[TOUCH] calibration loaded from NVS`；点屏幕串口打印 `[TOUCH] tap x=... y=...`；有通知时点击立即关闭（主机日志 `notify_ack dismissed` + `refresh_rect ... -> 180 块`）。
5. 稳定性/异常：拔掉主机端（`fuser -k -n tcp 8098`）再启动 → 设备 3–5s 重连；重启 ESP32 → 自动连 WiFi + WS。
6. 串口关键日志：`[DEV] WiFi OK ip=...`、`[DEV] WS connected hello=...`、`[DEV] toast shown: app=... title=...`、`[DEV] toast dismissed (timeout|dismissed)`、`[TOUCH] calibration loaded from NVS`、`[TOUCH] tap x=... y=...`。
7. 配网：长按 BOOT 2.5s（或串口 `portal`）→ 手机连 `DeskCast-XXXX` → `192.168.4.1` 选 WiFi/填主机 → 保存 → 串口 `[PORTAL] WiFi OK` → `[PORTAL] AP closed` → `WS connected`。
8. OTA：`POST /api/ota` 上传新版本 .bin → 串口 `[OTA] upload ok, restarting` → 重连后 hello 的 `fw` 为新版本。
9. 单文件：`scripts/build_linux.sh` → `dist/deskcast-host --no-tray --port 8099` → `/api/status` 可访问。
10. 页面：打开控制台右上角「API 文档」→ `/api-docs` 正常显示、代码块可复制；点「亮色/暗色」切换主题并刷新后保持；控制台「设备连接」填 ESP32 IP 点「连接 / 应用」→ 设备 1s 左右重连，当前目录生成 `deskcast.json` 并写入 `device_address`。
11. 屏上触摸 UI：真机点右上角「WiFi 设置」→ 状态菜单显示 IP/主机/时间；「切换 WiFi」→ 列表 → 选网络 → 键盘输入 → 连接 → 结果页显示 IP/时间 → 返回投屏；串口 `tap` 可按上文路径回归；`time` 应输出当前 NTP 时间。

---

## 6. 发布流程（公开 GitHub 仓库）

公开仓库：<https://github.com/shixiuhai/deskcast>（MIT）。当前版本 `v0.2.3`（tag `v0.2.3`；v0.2.2 的主机页面/设备地址配置改动合并随本版发布；上一发布版 `v0.2.1`）。只提交代码、需求/实现/开发/接线文档与 CHANGELOG；**不要提交**私有笔记、`secrets.h`、`.venv`、`.pio`、日志、本机备份（`.gitignore` 已配置）。

### 6.1 提交与发布

```bash
cd deskcast
git status                                # 确认没有 secrets.h / .venv / .pio / *.log / 私有笔记
git add -A
git commit -m "feat: ..."
git push origin main
```

发布 tag / GitHub Release（登录有仓库写权限的 `gh` 账号后）：

```bash
git tag v0.2.3 && git push origin v0.2.3
gh release create v0.2.3 --title "v0.2.3" --notes-file CHANGELOG.md
# 上传 Release 附件（文件名保持清晰）：
#   deskcast-host-windows-x64.exe     GitHub Actions Windows 产物
#   deskcast-host-linux-x64           GitHub Actions 或 scripts/build_linux.sh 产物
#   deskcast-v0.2.3-firmware-clean.bin 不含 secrets.h 的固件构建
gh release upload v0.2.3 <files...>
```

### 6.2 版本号与发布检查

- 主机端版本：`host/deskcast_host/__init__.py` 的 `__version__`；固件：`firmware/deskcast_device/src/main.cpp` 的 `FW_VERSION`（会出现在串口日志、hello 与设备 HTTP `GET /`）。
- **公开固件产物必须去掉 `include/secrets.h` 再编译**：本地编译会把它里面的 WiFi SSID/密码和主机 IP 作为默认值编进 `firmware.bin`。打包 Release 附件前把 `secrets.h` 临时移走重新 `pio run`，并用 `strings firmware.bin | grep -E "<SSID>|<密码>"` 确认查不到（或直接对比无 `secrets.h` 编译的产物）。刷机用户用 `secrets.example.h` 或长按 BOOT 配网。
- 检查清单：
  1. `docs/implementation.md` 的「需求→实现对照」和「当前状态」是最新的；
  2. 协议变化已写进 §5，`tiles.py` 与 `main.cpp` 一致；
  3. 固件 `pio run` 通过且 Flash 没溢出；
  4. `pytest` 通过 + 手工回归 §5 全部通过；
  5. `git grep -nE "WIFI_PASS|password|secret"` 不包含真实凭据；
  6. 仓库根有 `LICENSE`（MIT）；README 写明授权协议；
  7. 提交信息 + tag（如 `v0.2.3`）→ `git push && git push --tags`。
- 固件产物：`firmware/deskcast_device/.pio/build/esp32dev/firmware.bin` 可附到 GitHub Release；**从源码烧录仍以 `pio run -t upload` 为准**（含 bootloader/分区表）；仅刷 `firmware.bin` 适合分区不变时升级 app。Release 附件命名为 `deskcast-vX.Y.Z-firmware-clean.bin` 提醒是不含凭据的干净构建。

### 6.3 打包发布（单文件托盘可执行）

- Linux：`cd host && scripts/build_linux.sh` → `dist/deskcast-host`（PyInstaller onefile，带 `deskcast_host/web`；需在打包机器上装好 `requirements-dev.txt`）。
- Windows：在 Windows 上 `cd host` → `scripts\build_windows.ps1`（或 GitHub Actions 的 `build-and-test` 工作流自动产出 artifact：`deskcast-host-windows` / `deskcast-host-linux` / `deskcast-device-firmware`）。
- 发布时把产物附到 GitHub Release；版本号同步 `host/deskcast_host/__init__.py` 与固件 `FW_VERSION`，更新 `CHANGELOG.md`。

---

## 7. 常见故障排查

| 现象 | 原因/处理 |
|---|---|
| `pio run -t upload` 报串口占用 | 用 `fuser -v /dev/ttyUSB0` 查占用进程并停掉（扫描串口的其他小屏管理服务是常见原因） |
| 找不到串口 | `lsusb` 应有 `10c4:ea60 CP210x`；换数据线/口；`ls /dev/ttyUSB*`；权限（root 或 dialout） |
| PlatformIO 下载巨大/断流 | 当前固定 `espressif32@6.13.0`。不要用 9.x（拉 RISC-V 和 xtensa 两套 >1GB 工具链，本机实测容易 ConnectionReset） |
| 编译固件报 Flash 超限 | 已启用 1.875MB app 分区（当前 71.9%）；不够时精简字体/代码或调大分区（§2.4） |
| 屏幕只有背光无画面 | 按 [wiring.md](wiring.md) 逐针核对接线（RESET→TX2、DC→RX2、SDI→D23、SDO→D19）；用 `firmware/tft_bringup` 轮换确认面板配置 |
| 设备不连主机 | 确认 `secrets.h` 的 SSID 是 2.4G、HOST_IP 是主机 LAN IP、同一子网；主机端 8098 监听 `ss -ltnp | grep 8098`；串口看 `WiFi OK ip=` |
| WS 刚连上 ~3s 就断 | 不要启用 Links2004 的 `ws.enableHeartbeat()`（已知坑，已移除）；由主机端 ping_interval 负责心跳 |
| 设备一直连不上 WiFi / 换网络 | 长按 BOOT 2.5s 进配网；手机连 `DeskCast-xxxx`，浏览器打开 `http://192.168.4.1`（扫描结果异步加载，等几秒）；保存后 15s 内没连上会提示超时，可重试 |
| `/api/monitors` 或 `/api/screenshot` 报错 | 当前进程没有 `DISPLAY`（无桌面环境需先起 Xvfb 并设置 `DISPLAY`）；headless 时不抓屏，pattern 仍可用 |
| Web 控制台打不开 | 用主机 LAN IP:8098（不是 127.0.0.1）；防火墙放行 TCP 8098；确认进程在跑 `tail agent.log` |
| 通知不弹/中文乱码 | 串口应出现 `[DEV] toast shown`；确认发的是 `{"type":"notify",...}` JSON 且 `title` 非空；中文字体是 `efontCN_16`（GB2312 常用字） |
| 状态里 device 数量 >1 | 新版会在同 IP 重连时自动清理旧会话；若仍有残留等心跳超时或重启主机端 |
| 托盘在无桌面/服务器上不停报 "Failed to dock icon" | 没有系统托盘管理器；用 `--no-tray` 启动 |
| 窗口列表为空 | Linux 需 `DISPLAY` 和 `xdotool`；Windows 需 `pywin32`（`pip install pywin32`）；Wayland 暂不支持 |
| OTA 上传超时/失败 | 确认主机能访问设备 `http://<设备IP>/`（同一局域网、无客户端隔离）；`/api/status` 里设备 IP 正确；上传的是 `firmware.bin` |
| 触摸没反应 / 坐标乱 | 先做 4 点校准（Web「触摸校准」或串口 `cal`）；检查 T_CLK/T_DIN/T_DO/T_CS → D25/D26/D34/D33，T_DIN/T_DO 容易接反；串口应打印 `[TOUCH] calibration loaded from NVS` 或 `saved` |
| 校准中途卡住/没保存 | 4 个点必须按提示依次点完；中途断电/复位不会写入 NVS，重新触发校准即可；校准期间 WS 短暂无响应正常 |
| USB 重烧后仍是旧固件 | OTA 切换了启动分区；先 `esptool.py --port /dev/ttyUSB0 erase_flash` 再 `pio run -t upload` |
| 设备成功 OTA 后串口/主机显示旧版本 | 等待 3–5s 重连，hello 里 `fw` 应为新版本 |
| 区域抓屏数字跳得奇怪/很慢 | 检查抓的区域是不是全屏动画；全屏变化需要发 600 块/帧，WiFi 带宽有限，属预期 |
| 控制台「连接 / 应用」报 502/设备没有响应 | 确认 ESP32 与主机同一网段且 IP 正确（浏览器或 `curl http://<esp32>/` 应返回版本 JSON）；设备 WiFi 未配置时先用串口/配网门户配置 WiFi；设备旧固件（< v0.2.2）没有 `POST /config`，需先 USB 刷 v0.2.2 |
| `deskcast.json` 没生成/位置不对 | 配置文件写在启动进程的当前工作目录；托盘/双击启动时是程序所在目录或系统默认工作目录，看启动日志 `config file: ...`；用 `cd <目录> && ./deskcast-host` 可固定位置 |
| API 文档页样式丢失/白屏 | 确认 `/style.css`、`/theme.js`、`/api-docs` 都能访问（新版服务提供）；旧版二进制重启为新版本；浏览器强刷清缓存 |
| 屏上「WiFi 设置」按钮点不到/不准 | 先做 4 点触摸校准（状态菜单->触摸校准，或 Web/串口 `cal`）；按钮区域 x 384-479、y 0-31；可串口 `tap 420 16` 验证软件逻辑 |
| 屏上 WiFi 列表为空 | 只扫 2.4G；点「刷新」等约 3 秒；隐藏网络用「手动输入」；ESP32 不支持 5G/WPA3 企业认证 |
| 屏上点击不灵敏/偶尔没反应 | 确认烧的是 v0.2.3+（`pin_int=-1` 始终轮询，T_IRQ 可不接；每 15ms 采样）；重新做 4 点校准；右上角按钮命中区已外扩到 x 356-479 / y 0-51；按键局部刷新约 15ms，整屏切换本身约 0.2-0.3s（ILI9488 27MHz fillScreen 约 136ms） |
| 切入 WiFi 列表时投影断一下 | 正常：扫描前主动断开 STA 避免异步扫描失败/WS 掉线，扫描约 2.9s 后自动恢复已保存网络，WS 约 1-2s 重连 |
| 屏上连接 WiFi 失败 | 15 秒超时后显示失败页；检查密码/信号（仅 2.4G）；失败不覆盖旧配置，关闭后自动重试旧网络；可点重试/换网络或重启设备 |
| 屏上时间显示「NTP 同步中...」 | ESP32 需要能访问外网 NTP（`ntp.aliyun.com` 等）；确认路由器允许 UDP 123；时区固定 UTC+8 |
| 打开状态菜单时投影卡住/通知没弹 | 设计如此：UI 打开时跳过瓦片并让通知回 `busy`；点「关闭返回」后会请求全屏刷新恢复投影 |

---

## 8. 交接清单（接手时先看）

- **硬件**：ESP32 30-pin + 3.5" 480×320 ILI9488 SPI 屏（XPT2046 触摸已接，独立 HSPI）+ 喇叭模块（未接）；接线按 [wiring.md](wiring.md)（显示与触摸均已实测）。
- **项目位置**：仓库根目录；WiFi/主机配置 `firmware/deskcast_device/include/secrets.h`（0600，不入库）。
- **运行的服务**：主机端 `python -m deskcast_host` 监听 `:8098`（日志 `host/agent.log`）；无桌面环境另起 `Xvfb`（例 `:99`）。配置在启动目录 `deskcast.json`。
- **设备**：ESP32 上电自动连 WiFi + WS；设备 IP 由路由器 DHCP 分配（串口日志 `WiFi OK ip=...` 可看）。
- **重启后恢复**：按 §4.1 起主机端（无桌面则先起 Xvfb）；ESP32 上电自动重连；浏览器打开 `http://<主机IP>:8098/`。
- **配网方式**：点屏幕右上角「WiFi 设置」→「切换 WiFi」直接扫描/键盘输入（v0.2.3）；或长按 BOOT 2.5s → 手机连 `DeskCast-xxxx` → `http://192.168.4.1`（兜底）；主机地址在控制台「设备连接」填 ESP32 IP 推送（v0.2.2）。
- **主机端运行**：`cd host && .venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098`（桌面默认托盘）。
- **测试**：`cd host && .venv/bin/python -m pytest -q tests/test_deskcast.py`（12 项）；CI workflow `.github/workflows/ci.yml`。
- **已做/未做清单**：见 [implementation.md](implementation.md) §4 与 §8；后续项见 §9（喇叭硬件、Windows 实机联调、WGC/Wayland、token、发现、多设备 UI）。
