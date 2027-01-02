# DeskCast 开发与发布指南

面向接手项目的开发者：环境搭建、代码地图、怎么改/加功能、怎么编译烧录、配网调试、运行与发布、常见故障、交接清单。
配套文档：[需求](requirements.md) ｜ [实现说明](implementation.md) ｜ [接线](wiring.md)。

---

## 0. 交接速览（先读这里）

| 事项 | 位置 / 命令 |
|:--|:--|
| 版本对应 | 主机端 `0.4.2`；设备固件 `v0.3.5`；WebSocket 协议 `proto 2`（hello 带 `"rect":1`，兼容旧 `fmt=0`） |
| 主机端环境 | `cd host && python3 -m venv .venv && .venv/bin/pip install -r requirements-dev.txt` |
| 主机端测试 | `.venv/bin/python -m pytest -q tests/test_deskcast.py` → 24 passed |
| 启动主机端 | `.venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098`；浏览器开 `http://127.0.0.1:8098/` |
| 固件编译 | `cd firmware/deskcast_device && pio run`；产物 `.pio/build/esp32dev/firmware.bin` |
| 固件烧录 | `pio run -t upload`（CP2102 `/dev/ttyUSB0`，esptool 自动进 bootloader）；或见 §3.1 的干净构建步骤 |
| 串口诊断 | 115200 8N1：`status`（含 `spi=40000000Hz`、`drawLast/Avg/Max`）、`spitest`（GRAM 读回校验，会覆盖屏幕）、`portal`、`reboot` |
| 设备配网 | 长按 BOOT 2.5s → 连热点 `DeskCast-XXXX` → 浏览器 `http://192.168.4.1/` 保存 2.4G WiFi + 主机 IP；成功后写 NVS |
| 连到主机 | Web 控制台「设备与网络」填 ESP32 IP → 「连接 / 应用」；或 `POST /api/device/connect` |
| 测试依赖 | Linux 需要 DISPLAY + `xdotool`（窗口抓取）、`mss`；Windows 需要 `pywin32`（requirements 自动装） |
| 不入库 | `firmware/deskcast_device/include/secrets.h`（本地 WiFi 默认值）、`docs/private-notes.md`、`.venv`、`.pio`、日志、本机备份 |
| 公开固件要求 | **不包含 `secrets.h`**，bin 内不得出现 SSID/密码/主机 IP；本机 NVS 保存的配置在重新烧录后保留 |
| 已知硬件边界 | ILI9488 SPI 40MHz 稳定上限（整屏写入约 95ms）；80MHz 实测 GRAM 校验失败（见 §4.6）；无 PSRAM/TE，无法完全消除整屏刷新的撕裂 |

---

## 1. 仓库地图

```
deskcast/
├── docs/                         需求 / 实现 / 开发指南 / 接线
├── firmware/
│   ├── tft_bringup/              屏幕点亮诊断固件（轮换 4 种面板配置）
│   └── deskcast_device/          正式固件（v0.3.5：无触摸；BOOT 配网 + 瓦片/裁边 JPEG + 通知 + 旋转/镜像）
│       ├── platformio.ini        espressif32@6.13.0, LovyanGFX, WebSockets, ArduinoJson
│       ├── partitions.csv        OTA 双 app 各 1.875MB
│       ├── include/secrets.h     WiFi/主机默认值（本地生成，不进 git）
│       └── src/main.cpp          配网门户/NVS/设备HTTP/瓦片合并/JPEG/通知/OTA（中文注释）
└── host/
    ├── requirements.txt          运行依赖（Windows 条件安装 pywin32）
    ├── requirements-dev.txt      测试 + pystray + PyInstaller
    ├── assets/                   应用图标 deskcast.ico / deskcast.png（Windows exe 图标、托盘、favicon）
    ├── deskcast_main.py          PyInstaller 入口
    ├── scripts/build_linux.sh / build_windows.ps1
    ├── deskcast_host/
    │   ├── __init__.py           版本号 __version__
    │   ├── __main__.py           CLI / 托盘 / 首次在当前目录生成 deskcast.json
    │   ├── agent.py              帧生产、设备会话、瓦片/JPEG 发送、通知、设备地址/信息/重启、方向
    │   ├── settings.py           deskcast.json 读写（当前执行目录）
    │   ├── server.py             FastAPI 路由 + WebSocket + 页面/静态资源
    │   ├── sources.py            抓屏源 + Windows DWM/DPI/窗口预览 + X11 xdotool
    │   ├── dbus_notify.py        Linux 桌面通知监听
    │   ├── pattern.py            内置测试画面
    │   ├── tiles.py              瓦片协议（16×16、RGB565、pack_tiles 行合并）
    │   └── web/                  index.html 控制台 / api.html API 文档 / style.css / theme.js
    ├── tools/test_window.py      480×320 动画测试窗口
    └── tests/test_deskcast.py    pytest 单元/API 测试（24 项）
```

### 1.1 固件 `src/main.cpp` 结构

| 区块 | 作用 |
|---|---|
| `LGFX` 类 | ILI9488 面板 + VSPI 40MHz（`SPI_WRITE_HZ` 可覆盖；不含触摸驱动） |
| 配置 NVS | `loadConfig/saveConfig/saveHostConfig`，命名空间 `deskcast` 字段 `ssid/pass/host/port/name` |
| 配网门户 | `PORTAL_HTML` + `handlePortalRoot/Scan/Config/Status/Save/NotFound` + `startPortal/closePortal`；`pending*` 暂存新配置，连上 WiFi 后才写 NVS |
| 设备 HTTP | `setupDeviceHttpRoutes`：`GET /`、`GET/POST /config`、`POST /reboot`、`POST /ota` |
| 画面 | `handleTiles`（瓦片行合并宽 `pushImage`，固定行跨度 `stageBuf`）、`wsEvent` 中 `type=0x03` 走 `drawJpg`（`fmt=1` 为裁边矩形 JPEG） |
| 通知 | `showToast/dismissToast`（`efontCN_16` 顶部 96px + `refresh_rect`） |
| 主循环 | 串口命令（`status`/`spitest`/`portal`/`reboot`）、门户状态机、设备 HTTP、WiFi 重连、WS、BOOT 键、5s 状态 |

**注意**：固件链接 `efontCN_16`，已启用自定义分区（1.875MB app）；v0.3.5 构建 Flash 69.6%、RAM 20.3%（含 16KB 瓦片 staging/run 缓冲）。

### 1.2 主机端要点

| 文件 | 职责 | 扩展点 |
|---|---|---|
| `agent.py` | `_producer_loop` 产帧；`handle_device` 收设备 JSON；`_send_loop` 瓦片/JPEG 发送；`send_notify`；`set_encoding`；`configure_device/get_device_info/reboot_device`；`fit_rect` 裁边发送；`status` | 新协议消息 → `handle_device` 分支；新状态 → `status()` |
| `sources.py` | Pattern/Region/Window 抓屏；`fit_rect()` 计算有效内容矩形（各 source 暴露 `content_rect`）；`list_monitors/list_windows/window_png/screenshot_png`；Windows DWM/DPI | 新抓屏源实现 `grab()/close()` 并维护 `content_rect`；Windows 枚举过滤在 `list_windows` |
| `tiles.py` | `to565`、`tile_diff`、`pack_tiles`、`rect_tiles`、`build_msg` | 改协议时同步 `main.cpp handleTiles` |
| `server.py` | 所有 HTTP/WS 路由与静态页 | 新接口加路由，Web/API 文档同步 |
| `web/index.html` | 控制台全部交互（无构建步骤） | 改完浏览器强刷；跑 pytest |
| `web/api.html` | 独立 API 文档 | 新接口/字段同步 |

## 2. 环境搭建

### 2.1 主机端 Python（Linux 示例）

```bash
cd host
uv venv --python /usr/bin/python3 --system-site-packages --clear .venv   # 或 python3 -m venv
.venv/bin/pip install -r requirements-dev.txt   # Windows 上会自动安装 pywin32
.venv/bin/python -m pytest -q tests/test_deskcast.py   # 24 passed
```

Windows 上需要 `pywin32`（已写入 `requirements.txt` 条件依赖）：`pip install -r host/requirements-dev.txt` 即可；CI 在打包前校验 `import win32gui`。

### 2.2 固件工具链

```bash
# 已有 PlatformIO 可直接用 pio（如 ~/.platformio/penv/bin/pio）；否则 pip install platformio
export PLATFORMIO_CORE_DIR=~/.platformio
pio --version
```

`platformio.ini` 固定 `platform = espressif32@6.13.0`（Arduino core 2.x），不要用 9.x（工具链巨大且本机容易断流）。

### 2.3 WiFi/主机默认值 `secrets.h`（仅本地开发，不入库）

```bash
cd firmware/deskcast_device/include
cp secrets.example.h secrets.h
# 编辑 WIFI_SSID / WIFI_PASS / HOST_IP / HOST_PORT；chmod 600 secrets.h
```

不创建 `secrets.h` 也能编译（干净固件）；正式使用通过 BOOT 配网把配置写入 NVS。**公开 Release 固件必须不带 `secrets.h` 编译。**

### 2.4 分区

`partitions.csv`：nvs 0x9000/0x5000、otadata 0xe000/0x2000、app0/app1 各 0x1E0000（1.875MB）。改分区后首次需要 USB 重新烧录 bootloader/分区表/app。

## 3. 固件：编译、烧录、调试

### 3.1 编译 & 烧录

```bash
cd firmware/deskcast_device
pio run              # 产物 .pio/build/esp32dev/firmware.bin
pio run -t upload    # 烧录（默认 upload_port=/dev/ttyUSB0，CP2102 自动进 bootloader）
```

**干净固件（发布/无本地 WiFi 密码）**：先临时移走 `include/secrets.h` 再编译，产物复制为 `deskcast-vX.Y.Z-firmware-clean.bin`，用 `strings firmware.bin | grep -E 'SSID|WIFI_PASS|主机IP'` 验证无凭据后恢复 `secrets.h`。NVS 中保存的 WiFi/主机/旋转配置在 USB 烧录后保留（不要 `erase_flash`）。

烧录前确认 `/dev/ttyUSB0` 没被占用：`fuser -v /dev/ttyUSB0`；Linux 需要当前用户在 `dialout` 组或用 root。串口 115200 8N1。

串口调试命令（发一行文本）：

- `status`：打印 WiFi 状态、省电模式、IP、RSSI、heap、WS/portal、rxTiles、`spi=...Hz`、`drawLast/Avg/Max`（JPEG 解码+绘制耗时 µs）、`drawN`；
- `spitest`：写满屏确定性图案后用 MISO 读回 GRAM 逐像素比对（`bad=0` 表示该 SPI 频率当前信号完整；会覆盖屏幕，测完主机下一帧会重绘）；
- `portal`：打开配网热点（等同长按 BOOT 2.5s）；
- `reboot`：重启。

**设备 HTTP `/ota` 注意**：固件保留了 `POST /ota`（multipart 字段 `firmware`），但设备绘制投屏帧时主循环每次 `handleClient` 间隔变长，高帧率推流中上传 1.3MB 可能超过 1–2 分钟或超时；推荐 USB 串口 `pio run -t upload`，或先把主机 FPS 降到 1~2 再 OTA。主机端 v0.3.5 起已移除 Web 控制台 OTA 与 `/api/ota` 代理。

### 3.2 BOOT 配网调试流程

1. 串口发 `portal`（或真机长按 BOOT 2.5 秒），日志出现 `[PORTAL] AP=DeskCast-XXXX ip=192.168.4.1`，屏幕显示 `WiFi setup / DeskCast-XXXX`。
2. 手机或电脑连接该开放热点（无密码）。要自动弹门户需系统支持 captive portal；否则浏览器打开 `http://192.168.4.1/`。
3. 页面应显示 `DeskCast-XXXX`、扫描结果（去重排序）。接口：
   - `GET /config` → 当前 NVS 配置（ssid/host/port/ap）；
   - `GET /scan` → `{"networks":[{"ssid","rssi","enc"}],"scanning":false}`；
   - `GET /status` → `{"state":"idle|connecting|connected|failed","error","ip","ssid_target","ap"}`；
   - `POST /save`（表单 `ssid/pass/host/port/name`）→ `{"ok":true}`。
4. 保存后：`state=connecting`；成功时串口打印 `[PORTAL] WiFi OK ... saved to NVS ssid=... host=...`，页面显示 IP，约 1.8s 后 `[PORTAL] AP closed`，设备重连主机；失败 15s 后 `state=failed`，日志 `STA connect timeout`，旧 NVS 保持不变。
5. 排查 nvs 持久化：编译不带 `secrets.h` 的干净固件烧录（不擦 NVS）后复位，设备应仍能连上之前保存的 WiFi（串口 `WiFi OK`）。

### 3.3 点亮诊断（换屏/不显示）

```bash
cd firmware/tft_bringup && pio run -t upload
```

屏幕每 4 秒轮换 红 ILI9488 inv0 / 绿 inv1 / 蓝 ST7796 inv0 / 黄 inv1，BOOT 键切换。接线排查见 [wiring.md](wiring.md)（RESET→TX2、DC→RX2、SDI→D23、SDO→D19 最容易错）。

### 3.4 日常固件修改流程

1. 改 `src/main.cpp`；关键流程补中文注释；
2. `pio run` 看 Flash（当前 69.6%）与 RAM（20.3%）；
3. `pio run -t upload`；
4. 串口/主机日志确认：`WiFi OK` → `WS connected` → `keyframe` → 画面更新；发通知确认浮层；切窗口确认无花屏；
5. 同步更新 `docs/implementation.md`、协议章节、CHANGELOG。

**协议同步规则**：`tiles.py build_msg/pack_tiles` ↔ `main.cpp handleTiles`；整帧 JPEG `[0x03,0,seq_lo,seq_hi]+JPEG` 与裁边 JPEG `[0x03,1,seq_lo,seq_hi,x,y,w,h(u16×4)]+JPEG` ↔ `wsEvent` 的 `drawJpg`；`hello` 的 `proto:2/rect:1` 能力位决定主机是否发送裁边帧；JSON 消息两边同步；字段写入 `docs/implementation.md §5`。

## 4. 主机端：运行、调试、加功能

### 4.1 启动 / 停止

```bash
cd host
DISPLAY=:101 .venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098 --fps 10
# 真实桌面去掉 --no-tray，托盘菜单可打开 Web 控制台
```

停止：`fuser -k -n tcp 8098`。启动日志会打印 `config file: <当前目录>/deskcast.json`。

### 4.2 设备与网络

- 页面「设备与网络」：填 ESP32 IP → 「连接 / 应用」→ `POST /api/device/connect` 推本机地址；「刷新设备信息」读 `/api/device/info`；「重启设备」调 `/api/device/reboot`。
- 命令行等价：

```bash
curl -s http://127.0.0.1:8098/api/device/info
curl -s -X POST http://127.0.0.1:8098/api/device/connect -H 'Content-Type: application/json' -d '{"address":"192.168.1.50"}'
curl -s -X POST http://127.0.0.1:8098/api/device/reboot
```

### 4.3 投屏源、窗口与视频模式

```bash
# 测试画面
curl -s -X POST http://127.0.0.1:8098/api/source -H 'Content-Type: application/json' -d '{"mode":"pattern","fps":10}'

# 显示器区域（Xvfb 测试窗口 480×320 @80,80）
DISPLAY=:101 .venv/bin/python tools/test_window.py &
curl -s -X POST http://127.0.0.1:8098/api/source -H 'Content-Type: application/json' \
  -d '{"mode":"region","monitor":1,"left":80,"top":80,"width":480,"height":320,"fps":10}'

# 窗口列表 / 窗口源 / 窗口实时预览
curl -s http://127.0.0.1:8098/api/windows
curl -s -X POST http://127.0.0.1:8098/api/source -H 'Content-Type: application/json' \
  -d '{"mode":"window","window_id":"<id>","title":"<标题>","fps":10}'
curl -s -o /tmp/win.png "http://127.0.0.1:8098/api/window/preview?window_id=<id>"

# 视频模式（JPEG）/ 切回瓦片
curl -s -X POST http://127.0.0.1:8098/api/encoding -H 'Content-Type: application/json' -d '{"mode":"jpeg","quality":40}'
curl -s -X POST http://127.0.0.1:8098/api/encoding -H 'Content-Type: application/json' -d '{"mode":"tiles"}'
```

Web 控制台：显示器截图每 2 秒自动刷新（拖拽时暂停）；选窗口后截图高亮橙色框并显示每 2 秒刷新的窗口实时预览；点「应用投屏」/「投此窗口」后右下角 toast 提示成功；区域框选支持触屏 Pointer Events，日志保留滚动位置并支持复制；「屏幕方向」可切换 0/90/180/270° 与水平/垂直镜像。

### 4.4 通知与固件烧录

```bash
.venv/bin/python -m deskcast_host notify "构建完成" "耗时 42s" --priority normal --sound ding
curl -s -X POST http://127.0.0.1:8098/api/notify -H 'Content-Type: application/json' \
  -d '{"app":"DeskCast","title":"测试通知","body":"中文正文","priority":"high","ttl":4000}'
# 固件烧录：优先 USB 串口 `cd firmware/deskcast_device && pio run -t upload`
# 设备 HTTP `POST /ota` 仍保留（multipart 字段 firmware），但投屏高帧率时主循环忙会导致上传很慢/超时；
# 主机端 v0.3.5 起不再提供 Web OTA 与 /api/ota 代理
```

USB 烧录（`pio run -t upload`）约 30 秒（含编译）；成功日志 `Wrote ... at 0x00010000 ... Hash of data verified`，重启后串口/主机 hello 的 `fw` 变为新版本。Linux 桌面通知监听：`--notify-listen`。

### 4.5 修改/扩展代码

- **加接口**：`server.py` 加路由 → `web/index.html` 调用 → `web/api.html` 写文档 → 补 pytest。
- **加抓屏源**：`sources.py` 实现 `grab()/close()` → `Agent.set_source()` → `/api/source` → 控制台选项。
- **改主机端后**：重启 host → 浏览器强刷 → `pytest` → 手工回归 §5。

## 5. 测试与验证清单

自动化：

```bash
cd host
.venv/bin/python -m pytest -q tests/test_deskcast.py      # 24 passed
export PLATFORMIO_CORE_DIR=~/.platformio
pio run -d firmware/deskcast_device
pio run -d firmware/tft_bringup
```

手工/端到端：

1. 开机：串口 `WiFi OK` → `WS connected` → `keyframe`，屏幕显示当前源；`/api/device/info` 返回名称/固件/IP/主机/热点名。
2. 投屏：`/api/source` 切 pattern/region/window，预览更新；控制台点「应用投屏」右下角 toast「投屏已切换：…」。
3. 窗口：`/api/windows` 列出窗口；控制台选窗口显示截图橙色框 + 每 2 秒刷新的窗口预览；「投此窗口」后预览跟随窗口移动。
4. 通知：发中文通知，屏幕顶部 96px 浮层；超时/短按 BOOT 关闭；主机日志 `refresh_rect (0,0,480,96) -> 180 块`。
5. 配网：长按 BOOT 2.5s（或串口 `portal`）→ 手机/电脑连 `DeskCast-XXXX` → 开 `http://192.168.4.1`（自动弹门户）→ 扫描列表 → 选 2.4G WiFi/密码/主机 IP → 保存 → 页面显示 IP → 热点 1.8s 后关闭 → 设备重连主机。
6. NVS：上一步保存成功后，`pio run` 编译不含 `secrets.h` 的干净固件并烧录（不擦 NVS）→ 复位/断电重启 → 设备仍连上该 WiFi 和主机；错误密码配网失败 15s 后旧配置仍可重连。
7. 重启：控制台「重启设备」（或 `POST /api/device/reboot`）0~1s 内返回成功，设备约 5–7s 重启并自动重连。
8. 视频模式：全屏高变化窗口 + FPS 30 + 勾选「视频模式（JPEG）」→ 状态 dev fps 约 7–8，heap 稳定；取消勾选回到瓦片模式自动全屏重发。
9. 固件烧录（脚本/`pio run -t upload` 或直接设备 `/ota`）→ 串口日志 → 重连后 hello `fw` 新版本。
10. Web/API：亮暗主题切换刷新后保持；`/api-docs` 页面可打开、代码块可复制；日志/历史正常。
11. 单文件：`scripts/build_linux.sh` → 空目录运行 `dist/deskcast-host --no-tray --port 8099` → 当前目录生成 `deskcast.json`，`/`、`/api-docs`、`/style.css`、`/theme.js`、`/api/settings` 均 200。

### 4.6 投屏优化参数速查

- `firmware/deskcast_device/src/main.cpp`：`SPI_WRITE_HZ` 默认 `40000000`（40MHz，整屏写入约 94–95ms）；若长杜邦线出现花屏/不稳定改为 `27000000`。`platformio.ini` 的 `-DWEBSOCKETS_TCP_TIMEOUT=15000` 把 WS 读帧超时从 5s 放宽到 15s（防止 2.4G 卡顿误断）；`wsEvent` 支持 0x03 `fmt=0` 整屏与 `fmt=1` 裁边 JPEG。
- **80MHz SPI 深度测试结论（2026-01-02，当前硬件/杜邦线）**：用 `-DSPI_WRITE_HZ=80000000` 编译后，串口 `spitest` 写满屏确定性图案并经 MISO 读回 GRAM：写入耗时从 94ms 降到 49ms，但 **153,600 像素中 153,583 像素不一致（99.989%）**，JPEG 绘制耗时约 68ms 但画面数据错误；60MHz 请求被 ESP32 时钟分频舍入回 40MHz（write_ms 仍 95ms，bad=0）。因此固件默认保持 40MHz，禁止默认启用 80MHz；换短排线/不同屏模组后可改 `-DSPI_WRITE_HZ=80000000` 并用 `spitest` 复测，`bad=0` 才可用。
- **串口诊断**：`status` 输出 `spi=...Hz drawLast/Avg/Max=...us drawN=...`，用于对比不同 SPI 频率/优化；`spitest` 做写读回校验（会覆盖画面）。40MHz 基线实测：全屏 `pushImage` 写 94ms，全屏 `drawJpg` 约 97–98ms，裁边 480×270 约 82–83ms。
- 瓦片合并：`MAX_RUN_TILES=16`、`stageBuf` 固定行跨度（16 块宽）暂存，flush 时按实际宽度紧凑拷到 `runBuf` 再 `pushImage`；不要在写入过程中改变行跨度。
- 编码模式：`agent.py` 默认 `auto`（变化 >`AUTO_JPEG_TILES=90` 块自动走 JPEG，局部变化外接矩形 ≤60% 内容区时发 `fmt=1` ROI 补丁，进入运动期 `AUTO_JPEG_HOLD_S=1.5s` 内只发 JPEG）；`_encode_jpeg` 画质优先（默认/上限 q90、优先 ≤15KB、单帧硬上限 15.3KB，`optimize=True` 最优 Huffman 表）；固件 `wsEvent` type=0x03 用 `lcd.drawJpg` 解码；hello `rect=1` 时主机先发整屏帧清屏再发 480×270 等内容矩形裁边帧。
- **低延迟策略（v0.4.2）**：`_send_loop` 每次发送前 `_wait_ws_ready()` 等待上一帧排空（用户态写缓冲 0 + 内核发送队列 ≤4KB），只取最新帧；编码期间新帧到达会丢弃旧编码帧；WebSocket transport 写缓冲水位 8KB/4KB + `SO_SNDBUF=8KB` + `TCP_NODELAY`。实测 backlog 稳定 1；帧率会按设备可持续速度下降（2.4G 下全屏 q90 约 3–5fps），用帧率换最低延迟。
- 方案对比/实测数据/后续方向（UDP 快路径、加大 lwIP TCP 窗口、行带 JPEG 解码等）见 [implementation.md §1.12](implementation.md#112-投屏性能与压缩方案调研与取舍v031)。

## 6. 发布流程（公开 GitHub 仓库）

公开仓库：<https://github.com/shixiuhai/deskcast>（MIT）。当前代码版本：主机端 `v0.4.2`、固件 `v0.3.5`（裁边 JPEG proto 2 + 15s WS 超时 + 串口诊断）；触摸 UI 归档在分支 `archive/touch-ui-v0.2.3`（上一发布 tag `v0.2.3`）。
只提交代码、文档与 CHANGELOG；**不要提交**私有笔记、`secrets.h`、`.venv`、`.pio`、日志、本机备份。

### 6.1 提交与发布

```bash
cd deskcast
git status
git add -A && git commit -m "feat(firmware): ..."
git push origin main
# 发布 tag 以主机版本为准（CURRENT=v0.4.2）：
CURRENT=v0.4.2
git tag "$CURRENT" && git push origin "$CURRENT"
gh release create "$CURRENT" --title "DeskCast $CURRENT" --notes-file /tmp/release-notes.md
gh release upload "$CURRENT" \
  /tmp/deskcast-host-windows-x64.exe#deskcast-host-windows-x64.exe \
  /tmp/deskcast-host-linux-x64#deskcast-host-linux-x64 \
  /tmp/deskcast-v0.3.5-firmware-clean.bin#deskcast-v0.3.5-firmware-clean.bin
# Linux 二进制：host/scripts/build_linux.sh；Windows exe 由 CI windows-latest 产出
```

> 发布前确认 `CHANGELOG.md` 已记录主机/固件版本对应；GitHub Actions 的固件构建必须不带 `secrets.h`；Release 附件命名与 tag 一致。

### 6.2 版本号与发布检查

- 主机版本：`host/deskcast_host/__init__.py::__version__`；固件：`main.cpp::FW_VERSION`。
- **公开固件必须不带 `secrets.h` 编译**：把 `include/secrets.h` 临时移走 → `pio run`（必要时 `rm .pio/build/esp32dev/src/main.cpp.o`）→ `strings .pio/build/esp32dev/firmware.bin | grep -E 'SSID|WIFI_PASS|192.168.'` 无匹配 → 复制为 `deskcast-vX.Y.Z-firmware-clean.bin` → 恢复 `secrets.h`。
- Windows 构建依赖 `pywin32`：`requirements.txt` 已含条件依赖；CI `host-build (windows-latest)` 会先跑 `python -c "import win32gui"` 再 PyInstaller，自动产出 `deskcast-host.exe`。
- 检查清单：`implementation.md` 状态/对照最新；协议同步（hello proto/rect、0x03 fmt=0/1）；`pio run` Flash ≤ 70%、RAM ≤ 25%；pytest 24 passed；`spitest` 在目标板 `bad=0`；`git grep` 无凭据/无私有笔记；根有 MIT LICENSE；README 写明授权；CHANGELOG 有版本条目；打 tag 并推送。

## 7. 常见故障排查

| 现象 | 原因/处理 |
|---|---|
| 找不到串口 / 烧录失败 | `lsusb` 应有 `10c4:ea60 CP210x`；`fuser -v /dev/ttyUSB0` 停掉占用程序（其他小屏管理服务也会扫串口） |
| PlatformIO 下载巨大/断流 | 固定 `espressif32@6.13.0`，不要用 9.x |
| 编译 Flash 超限 | 当前 69.6%，1.875MB app 分区；精简字体/代码或调大分区 |
| 屏幕背光无画面 | 按 [wiring.md](wiring.md) 核对（RESET→TX2、DC→RX2、SDI→D23、SDO→D19）；用 `tft_bringup` 轮换确认面板配置 |
| 屏幕花屏/乱码/残影 | 确认是 v0.3.2+ 固件（瓦片行合并已修复 fixed-stride 缓冲）；确认没有误用 `-DSPI_WRITE_HZ=80000000`（实测 80MHz 会大量像素错误，40MHz 才可靠）；串口 `spitest` 应 `bad=0`；长杜邦线可降 27MHz；整页 1080p 缩到 480×320 小字看不清属物理限制，请框选 480×320 区域 |
| 设备不连主机 | 确认 ESP32 与主机同网段；`curl http://<esp32>/` 应返回 JSON；串口 `status` 看 IP/WS；`/api/device/connect` 重推主机地址 |
| 设备偶发首次 WiFi 失败 | 固件会把失败日志打出来并在约 2s 后自动重试（loop 每 10s 重试 STA）；若长期失败检查 2.4G 信号/密码/是否 5G |
| BOOT 配网热点连上打不开页面 | 手机/电脑连 `DeskCast-XXXX` 后手动访问 `http://192.168.4.1`；关掉移动数据避免走蜂窝；热点是开放的 |
| 配网保存失败 | 页面提示 15s 超时；仅支持 2.4GHz/WPA2 个人；旧 NVS 配置保持不变，改对密码重试即可 |
| 配网成功后重启又连旧 WiFi | 只有 STA 连接成功才写 NVS；失败/取消不会保存；确认页面显示「WiFi 已连接，IP」再断电 |
| 配网后换电脑/换主机 IP | 设备连上后用主机端 Web 控制台「设备与网络」填 ESP32 IP 点「连接 / 应用」，设备立即回连新主机 |
| Windows 没有可选窗口 | 使用新版 exe（内置 pywin32；CI 校验）；页面会显示具体错误；Windows 上请用普通桌面窗口（最小化/工具/UWP 挂起窗口会被过滤） |
| 窗口投屏内容不对/被遮挡 | 当前按窗口几何抓屏，遮挡时抓到上层画面；WGC 抗遮挡未做；窗口移动时几何缓存 0.25s |
| 视频/全屏很卡 | 2.4G 延迟高 + ESP32 lwIP TCP 接收窗口 5760B；播放视频请勾选「视频模式（JPEG）」；尽量让 ESP32 靠近路由器、避开干扰、主机用单网卡 |
| 设备重启接口超时 | v0.3.2 已改为回包后 400ms 重启；旧固件升级 |
| 视频推流偶发断线/重连 | 2.4G 丢包/抖动可让设备端 WS 读超时；v0.3.5 已把 `WEBSOCKETS_TCP_TIMEOUT` 提到 15s，仍偶发时查信道/距离；主机日志 `设备关闭连接 ... code=1002` 可定位 |
| 日志里设备 `fps=0` 但 HTTP 正常 | 先查是否窗口被其他全屏窗口遮挡（截图/预览确认）；再用串口 `status` 看 `ws`/`drawN` |
| 控制台截图/预览不刷新 | 控制台每 2 秒自动刷新（拖拽框选时暂停截图刷新）；确认浏览器未休眠；窗口预览失败会在下方显示原因 |
| Web 控制台打不开 | 用主机 LAN IP:8098；防火墙放行；`ss -ltnp | grep 8098`；看 `host/agent.log` |
| 托盘在服务器上报 "Failed to dock icon" | 无系统托盘管理器，用 `--no-tray` |
| OTA 后仍是旧固件 | OTA 切换了启动分区；USB 重烧前先 `esptool erase_flash` 或擦 otadata |

## 8. 交接清单

- **硬件**：ESP32 30-pin（ESP32-D0WD-V3，4MB Flash，无 PSRAM）+ 3.5 寸 480×320 ILI9488 SPI 屏（显示 9 针接线见 [wiring.md](wiring.md)）；触摸硬件已接线但固件不启用（归档分支 `archive/touch-ui-v0.2.3`）；喇叭未接。
- **项目位置**：仓库根目录；版本对应见 `CHANGELOG.md`（当前主机 `0.4.2` / 固件 `v0.3.5`）。
- **本地敏感文件**：`firmware/deskcast_device/include/secrets.h`（0600，不入库）；设备 NVS 保存 WiFi/主机/旋转/设备名；公开 Release 固件不带 secrets。
- **运行服务**：主机端 `.venv/bin/python -m deskcast_host` 监听 `:8098`（日志 `host/agent.log`）；无桌面用 `--no-tray` 并另起 Xvfb（窗口抓取需要 X11 + `xdotool`）。
- **配置**：启动目录 `deskcast.json`（device_address / fps / encoding / jpeg_quality / rotation / mirror_h / mirror_v）；设备 HTTP `GET /config` 可查当前 fw/name/host/port/rotation/w/h。
- **配网方式**：长按 BOOT 2.5s → 手机/电脑连 `DeskCast-XXXX` → `http://192.168.4.1` → 选 2.4G WiFi/密码/主机 IP → 保存；成功后才写 NVS，失败/取消保留旧配置。
- **烧录方式**：`cd firmware/deskcast_device && pio run -t upload`（CP2102 `/dev/ttyUSB0`）；详见 §3.1。串口诊断 `status` / `spitest`。
- **测试**：主机端 `pytest -q tests/test_deskcast.py` → **24 passed**；固件 `pio run`（Flash 69.6% / RAM 20.3%）；实机串口自检 `spitest` → `bad=0`（40MHz）；CI `.github/workflows/ci.yml`。
- **已知限制与后续方向**：视频整屏重绘在无帧缓冲/TE 下仍可能有 SPI 扫描撕裂；80MHz SPI 当前硬件校验失败，默认 40MHz；2.4G 链路抖动仍可能造成偶发重连；WGC 抗遮挡未做。详见 [implementation.md](implementation.md) §4、§8。
