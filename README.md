# DeskCast

ESP32 + 3.5 寸 480×320 TFT（ILI9488）做的局域网「**窗口投影 + 通知**」副屏。
主机端（Windows / Linux 同一套 Python 代码）是单个可执行文件，启动后带托盘和内置 **Web 管理台**（默认 `http://<主机IP>:8098/`）；ESP32 通过 WebSocket 收画面瓦片或 JPEG 视频帧并直写屏幕，同时显示中文通知浮层。

> DeskCast 专注「窗口/区域投影 + 通知」：不做系统资源看板，不做语音，不做视频播放列表。

## 下载即用

到 [GitHub Releases](https://github.com/shixiuhai/deskcast/releases) 下载：

- Windows：`deskcast-host-windows-x64.exe`（单文件，双击运行，带控制台日志窗口 + 托盘）
- Linux：`deskcast-host-linux-x64`（`chmod +x` 后运行）
- 固件：`deskcast-vX.Y.Z-firmware-clean.bin`（不含任何 WiFi 凭据；用 `pio run -t upload` 或脚本/设备 `/ota` 烧录，Web 控制台不提供固件上传）

首次运行会在当前执行目录生成 `deskcast.json`，记录 ESP32 地址、帧率（fps）、编码模式等；迁移目录时带上它即可。

## ESP32 配网（BOOT 触发，手机或电脑都能操作）

固件不启用触摸；WiFi 配置统一由 **长按 BOOT 键** 触发的热点网页完成。新配置只有在真正连上 WiFi 后才写入 NVS（掉电/重启/重新烧固件都不会丢）；连接失败或取消时旧 WiFi 密钥保持不变。

1. **长按 ESP32 上的 BOOT 键约 2.5 秒**，直到屏幕显示 `WiFi setup` 和热点名（格式 `DeskCast-XXXX`，XXXX 取自 MAC 地址后四位，例如 `DeskCast-1A2B`）。设备会断开当前主机连接并开启一个开放热点（无密码）。
2. **用手机或电脑连接这个热点** `DeskCast-XXXX`。连上后通常会弹出配网页面（强制门户）；如果没有自动弹出，打开浏览器访问 **`http://192.168.4.1`**。
3. 页面里：
   - 选择扫描到的 **2.4GHz WiFi**（ESP32 不支持 5GHz；也可以手动输入隐藏网络名称）；
   - 输入 WiFi 密码（可点「显示」核对）；
   - 填写 **主机 IP**：运行 DeskCast 主机端那台电脑的局域网 IP（Windows 用 `ipconfig` 看，Linux 用 `ip addr` 看，例如 `192.168.1.20`）；端口默认 `8098`；设备名称可选。
4. 点 **「保存并连接」**。页面显示「正在连接…（最多 15 秒）」：
   - **成功**：页面显示「WiFi 已连接，IP：192.168.x.x」，约 1.8 秒后热点自动关闭，设备连回主机；之后每次重启都直接用这套配置。
   - **失败**（密码错/仅 5GHz/信号弱）：页面提示超时，热点不关闭方便重试；**NVS 里旧 WiFi 配置不会被覆盖**。
5. 之后在电脑上打开主机端 Web 控制台 `http://127.0.0.1:8098/`（或 `http://<主机IP>:8098/`），在「设备与网络」里填 ESP32 的 IP（页面会自动显示在线设备 IP），点「连接 / 应用」——主机把自己当前的地址推给设备并保存，设备约 1 秒内重连。

> 主机端和 ESP32 必须在同一个局域网/子网（例如 `192.168.1.0/24`），路由器不要开 AP 客户端隔离。配网门户只在长按 BOOT 时开启，连接失败不会自动开热点（设备只会在后台每 10 秒重试已保存的 WiFi）。

## 当前已实现（v0.4.2）

- **瓦片投影（清晰模式）**：主机抓屏 → 16×16 RGB565 差分 → WebSocket 二进制帧 → ESP32 固定行跨度暂存后按行紧凑合并宽 `pushImage` 直写（无整帧缓冲；v0.3.2 修复行距 bug 造成的错位/残影）；静止零流量，keyframe 600 块 / 40 条消息（约 309KB）。
- **自动编码（默认）**：小变化只发 16×16 瓦片（静态文字 1:1 清晰）；一次变化 >90 块瓦片（滚动网页/翻页/视频）自动改发 JPEG：变化集中在局部（外接矩形 ≤ 内容区 60%）时只发该矩形的裁边 JPEG 补丁（proto 2 `fmt=1`），只重绘变化区；铺满全屏时发整帧裁边 JPEG，整屏一次更新，**不再从上到下慢刷**；进入运动期后至少保持 1.5 秒 JPEG，不与局部瓦片增量混发。JPEG 质量优先：默认 q90（上限 90），优先 ≤15KB，WS 单帧硬上限 15.3KB；低延迟模式只发最新帧、最多 1 帧在途（旧帧直接丢弃，帧率降低换取同步）；ESP32 用 `drawJpg` 解码。也可手动选「瓦片（最清晰）」或「视频（JPEG）」；SPI 默认 40MHz；proto 2 设备支持只绘制 480×270 有效内容区的裁边 JPEG（跳黑边）。
- **等比缩放与屏幕方向**：屏幕区域/窗口按长边等比缩放到当前画布，短边黑边居中（16:9 → 480×270，上下各 25px 黑边），不拉伸；支持 0°/90°/180°/270° 旋转（横屏 480×320 / 竖屏 320×480）和水平/垂直镜像，Web 控制台即时切换，主机 `deskcast.json` 与设备 NVS 双持久化。
- **Web 控制台** `:8098`：
  - 亮色 / 暗色主题切换，独立 **API 文档页** `/api-docs`（通知、投屏源、编码模式、屏幕方向、设备连接、WebSocket/HTTP 协议、复制即用示例）
  - 「设备与网络」：ESP32 地址、一键配置回连（`POST /api/device/connect`）、设备信息（名称/固件/IP/回连主机/配网热点名）、**重启设备**、BOOT 配网步骤、`deskcast.json` 路径
  - 显示器截图每 2 秒自动刷新（可拖拽框选区域）；窗口下拉随系统窗口刷新，选中窗口在截图上高亮并显示**每 2 秒刷新的窗口实时预览**
  - 投屏源切换（测试画面 / 屏幕区域 / 窗口）、FPS 预设（10/15/20/30）、视频模式开关；每个操作都有右下角 toast 成功/失败提示
  - 通知测试与历史（Enter 发送）、日志（保留滚动位置/复制/刷新）
  - 交互细节：窗口列表未变化不重建（不打断下拉）、按钮处理中禁用、区域拖拽支持触屏/Pointer Events、隐藏标签页暂停轮询
- **Windows 窗口选择**：依赖 `pywin32`，枚举可见顶层窗口（过滤工具窗口、UWP 挂起窗口、最小化/过小窗口，使用 DWM 扩展边框和 DPI 感知坐标）；在 Web 控制台下拉选窗口 →「投此窗口」或选「窗口」→「应用投屏」，主机每帧按窗口当前位置抓屏并缩放到 480×320（窗口移动会跟随）。
- **Linux 窗口选择**：X11 下用 `xdotool` 枚举/取窗口几何，mss 抓屏；Wayland 暂不支持（后续 portal）。
- **通知**：`POST /api/notify`、CLI `notify` 子命令、Linux D-Bus 监听（`--notify-listen`）；设备顶部 96px 中文浮层（`efontCN_16`），超时或短按 BOOT 关闭，关闭后设备发 `refresh_rect`，主机自动补发被遮挡的 180 块瓦片。
- **配网**：BOOT 长按 2.5s 开 `DeskCast-XXXX` 热点 + 192.168.4.1 响应式页面（扫描 2.4G 列表、密码显示/隐藏、手动 SSID、连接进度/结果提示）；NVS 持久化，连接成功才写入，失败保留旧配置。
- **设备地址与屏幕方向**：`POST /api/device/connect` 经设备 HTTP `POST /config` 推送主机地址；设备 `/config` 同时支持改名与 `rotation`；`POST /reboot` 重启设备；`POST /api/orientation` 设置 0/90/180/270° 旋转与水平/垂直镜像（横屏 480×320 / 竖屏 320×480），主机与设备 NVS 双持久化。
- **桌面集成**：托盘（pystray，`--no-tray` 可关）；PyInstaller 单文件（Windows 由 CI 构建并嵌入 `assets/deskcast.ico` 应用图标，Linux 可用 `scripts/build_linux.sh`；Web 控制台/API 文档页同步使用 favicon 与托盘图标）。
- **测试/CI**：`pytest` 24 项通过；GitHub Actions 构建固件 + pytest + Linux/Windows 单文件（Windows 构建前检查 `win32gui` 可用）。

### 已归档：触摸 UI

v0.2.3 的 XPT2046 触摸驱动、4 点校准、屏上 WiFi 菜单/键盘/NTP 状态页已完整归档到 Git 分支 **`archive/touch-ui-v0.2.3`**（tag `v0.2.3`），当前 v0.3.5 精简固件已移除全部触摸代码和右上角「WiFi 设置」按钮。触摸硬件接线仍保留在 [docs/wiring.md](docs/wiring.md) 供以后重新启用参考。

## 文档

- [文档导航](docs/README.md) — 按角色/用途索引全部文档与快速命令
- [参与开发（Contributing）](CONTRIBUTING.md) — 贡献流程、开发约定、提交前自检
- [需求设计](docs/requirements.md) — 功能/非功能需求、协议、验收标准
- [实现说明](docs/implementation.md) — 状态快照、设计思路、架构、需求→代码对照、协议与 API、验证记录、限制与路线图
- [3.5" TFT ↔ ESP32 接线](docs/wiring.md) — 显示 9 针 + 触摸 5 针完整接线表、ESP32 针脚位置图、引脚占用总览（当前固件只用显示引脚）
- [开发与发布指南](docs/development.md) — 环境搭建、代码地图、编译烧录、配网调试、主机运行、测试清单、发布、故障排查、交接清单

## 快速开始（源码）

### 1) 烧录固件

```bash
# 可选：本地开发把 WiFi/主机默认值放 firmware/deskcast_device/include/secrets.h（已 .gitignore）；
# 正式使用直接烧干净固件并长按 BOOT 配网
export PLATFORMIO_CORE_DIR=~/.platformio
cd firmware/deskcast_device
pio run -t upload
```

### 2) 启动主机端

```bash
cd host
python3 -m venv --system-site-packages .venv
.venv/bin/pip install -r requirements.txt
.venv/bin/python -m deskcast_host --host 0.0.0.0 --port 8098 --fps 10
```

（真实桌面默认托盘；无桌面用 `--no-tray`。Linux 单文件：`scripts/build_linux.sh` → `dist/deskcast-host`。）

### 3) 使用

- 浏览器打开 `http://<主机IP>:8098/` → 「设备与网络」填 ESP32 IP 点「连接 / 应用」→ 选择测试画面/屏幕区域/窗口 → 点「应用投屏」（页面右下角会提示切换成功）。
- 发通知：

```bash
.venv/bin/python -m deskcast_host notify "构建完成" "耗时 42s"
# 或
curl -X POST http://127.0.0.1:8098/api/notify \
  -H 'Content-Type: application/json' \
  -d '{"title":"测试通知","body":"中文正文","priority":"normal","sound":"ding"}'
```

- 编码模式：默认「自动（推荐）」，一般不用改；追求最清晰文字可选「瓦片」，播放视频可选「视频（JPEG）」（选非瓦片会自动把 FPS 设为 30，再点「应用投屏」）。投屏性能/压缩方案取舍见 [implementation.md §1.12](docs/implementation.md#112-投屏性能与压缩方案调研与取舍v031)。
- 投影整页 1080p 时文字会因 480×320 物理分辨率缩小而变小；要看清文字请框选 480×320 左右的窗口/区域（1:1 最清晰）。

## 目录

```
deskcast/
├── LICENSE               MIT
├── docs/                 需求 / 实现 / 开发指南 / 接线
├── firmware/
│   ├── tft_bringup/      屏幕点亮与面板配置诊断（ILI9488/ST7796 × invert 轮换）
│   └── deskcast_device/  ESP32 固件：WiFi/BOOT 配网 + 瓦片/JPEG 渲染 + 通知 + OTA
└── host/
    ├── deskcast_host/    Python 主机端（FastAPI + WebSocket + Web 控制台 + API 文档）
    │   └── web/          index.html 控制台 / api.html API 文档 / style.css / theme.js
    └── tools/test_window.py  区域/窗口抓取测试窗口
```

## 路线图

- [x] 自定义分区表（OTA 双 app 各 1.875MB）
- [x] BOOT 触发 AP 配网门户（2.4G 扫描列表、密码显示、连接进度、成功页 IP、NVS 成功后写入/失败保留旧配置）
- [x] 设备 HTTP `/ota`（脚本烧录用；Web 控制台不再提供上传）；自动回滚待做
- [x] 窗口列表 + 选窗口跟随抓屏（Linux X11 xdotool / Windows pywin32 + DWM/DPI）；窗口实时预览；WGC 抗遮挡与 Wayland portal 待做
- [x] Windows / Linux 单文件可执行；Windows 依赖 `pywin32` 已纳入 requirements 与 CI 校验
- [x] Linux D-Bus 通知监听（`--notify-listen`）
- [x] Web 控制台亮/暗主题、API 文档页、设备信息/重启、操作 toast、截图与窗口预览自动刷新
- [x] Web 控制台交互迭代（窗口列表稳定刷新、日志/通知/设备按钮状态、移动端表格与触屏框选、移除 Web OTA）
- [x] 不同分辨率等比缩放（黑边 letterbox）；0/90/180/270° 旋转与水平/垂直镜像，横竖屏自动适配
- [x] 瓦片行合并 + JPEG 视频模式
- [ ] Windows 实机自动化联调、WGC 抗遮挡、Wayland portal、Windows MSIX 通知
- [ ] 提示音（确认喇叭模块）、token、UDP 发现、24h 稳定性测试

## 公开仓库约定

- 不提交：私有笔记、`include/secrets.h`（WiFi 凭据）、`.venv`、`.pio`、日志与构建产物（见 `.gitignore`）。
- 命名：目录/文件用语义名，不用 `m0/m1/m2` 之类的阶段编号。
- Python 使用包名绝对导入（`from deskcast_host.tiles import ...`），不用相对导入；关键代码带中文注释。

## 授权协议

本项目使用 [MIT License](LICENSE)。
