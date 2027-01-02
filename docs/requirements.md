# DeskCast 需求设计（v0.3.6）

日期：2027-01-01 ｜ 状态：v0.3.2 已实现（BOOT 配网/NVS 持久化/瓦片+JPEG 投屏/Web 控制台均已实测；触摸 UI 归档到分支 `archive/touch-ui-v0.2.3`，当前版本不启用触摸） ｜ 工作名：**DeskCast**（桌面投屏）

一句话：把 ESP32 + 3.5" 480×320 TFT 做成 Windows / Linux 电脑的「窗口投影 + 通知」局域网副屏。

## 1. 定位与边界

- **设备**：ESP32 + 3.5" 480×320 TFT + 喇叭（可选）+ BOOT 键；WiFi 2.4G 入网；USB 仅供电/烧录/串口日志。
- **主机**：Windows / Linux 各跑一个 Agent（同一代码库，双平台打包）；Agent 内置 Web 控制台。
- **主功能**
  1. 窗口/屏幕区域投影：主机抓帧 → 瓦片增量 → 设备直接写屏（不是视频流，不是虚拟显示器）。
  2. 通知：脚本/API、Linux 桌面通知、Windows 通知 → 屏幕弹窗 + 提示音。
- **不做系统资源看板**：CPU/内存/温度等资源监控不在此项目范围，DeskCast 只做投影 + 通知。
- **v1 不做**：语音、视频播放、音乐流、真正的系统扩展显示器（虚拟显示驱动）、键鼠反控、云端/外网。

## 2. 硬件基线（已核对）

| 项 | 现状 |
|---|---|
| 主控 | ESP32-D0WD-V3 rev3.0，双核 240MHz，**4MB Flash，无 PSRAM**，30-pin DevKit V1，CP2102 USB-UART |
| 屏幕 | 3.5" 480×320 SPI TFT（`480x320 V1.0` 红板），14 pin 排针（显示 VCC/GND/CS/RESET/DC/RS/SDI(MOSI)/SCK/LED/SDO(MISO) + 触摸 T_CLK/T_CS/T_DIN/T_DO/T_IRQ）；驱动 IC 实测为 **ILI9488**（invert=0，SPI 27MHz）；触摸 **XPT2046** 引脚已接线但 v0.3.2 固件不启用（归档），全部接线见 [wiring.md](wiring.md) |
| 喇叭 | 绿板小功放/播放模块，丝印未确认（MAX98357 / PAM8403 / DFPlayer 三者接法不同） |
| 按键 | BOOT = GPIO0（可当用户键），EN = 复位 |
| 原固件 | 已整片备份（wifi_densepose_csi_node，4MB）；烧 DesCast 会覆盖 |

接线见 [wiring.md](wiring.md)。

## 3. 角色与拓扑

```
Windows PC ─┐                                   ┌─ ESP32 + 3.5" 480×320 TFT + 喇叭
            ├─ DeskCast Agent（HTTP/WS :8098）──WiFi 2.4G──┤   LVGL 页面 + 瓦片直写（无帧缓冲）
Linux PC  ──┘  抓屏/通知/Web 控制台/OTA          └─ 配网页 + OTA（设备 HTTP :80）
```

- Agent 是服务端（HTTP + WebSocket），设备主动连 Agent；设备不需要被主机拨入（除设备自己的配网页）。
- 同一局域网可有多台电脑各跑 Agent；设备保存多组主机配置，在设备设置页或控制台里切换（v1 先 1 主 1 备）。
- 拓扑无云、无外网。

## 4. 用户场景

- **S1 Windows 桌面**：把终端/日志/聊天/文档窗口投到小屏；窗口内容变化才刷新；通知在屏上弹卡片 + 提示音。
- **S2 Linux 桌面**：同样能力（X11 直接抓；Wayland 经 portal 选窗）。
- **S3 脚本通知**：`curl -X POST http://127.0.0.1:8098/api/notify -d '{...}'` 或 `deskcast notify "构建完成"`；Claude Code hook / CI / cron 一条命令推上屏。
- **S4 待机**：没投屏时显示时钟 + 连接状态；通知照常弹。
- **S5 多机**：Windows 用一会儿切到 Linux——在设备设置页选主机，或让两台 Agent 同时在线由设备选。

## 5. 功能需求

### 5.1 设备端固件（D）

- **D-01 配网（长按 BOOT 触发）**：**长按 BOOT 2.5 秒** 开启 SoftAP（`DeskCast-XXXX`）+ `http://192.168.4.1` 响应式配置页（手机/电脑连上热点后自动弹门户或手动访问）：2.4G 扫描列表（去重/按信号排序/密码显示隐藏/手动 SSID）、填主机 IP/端口/设备名；先暂存 RAM 并尝试 STA 连接，**真正连接成功后才写入 NVS**；成功后页面显示 IP，热点保留约 1.8 秒再关闭；失败/取消**保留旧 NVS WiFi 密钥**；失败不会自动开热点，只每 10 秒重试 STA；首次无配置屏幕提示 `hold BOOT 2.5s`。
- **D-02 发现/连接**：优先进 UDP 广播发现同网段 Agent，mDNS 备选；支持手动 IP:端口；断线指数退避重连；状态栏显示已连主机。
- **D-03 投影渲染**：接收瓦片增量包直接写屏（RGB565/RGB666 按面板协商）；支持 keyframe / 局部重刷；无整帧缓冲；断线保留最后一帧或切待机页。
- **D-04 通知显示**：收到 notify JSON 弹卡片（应用名/标题/正文/时间，优先级、TTL）；超时/BOOT 关闭；高优先级提示音 + 边框高亮；关闭后请求主机重刷被遮挡区域（或通知只占固定条、不覆盖投影）。
- **D-05 声音**：喇叭接好后播提示音（ding/alert）、按键音；静音/音量存 NVS；没接喇叭静默降级。
- **D-06 页面**：投影页 / 待机时钟页 / 通知历史页 / 设置信息页（IP、RSSI、主机、fps、heap、版本、亮度）。
- **D-07 按键**：BOOT 短按 = 关通知/翻页；长按 2s = 菜单/重连；开机时不按住（避免进下载模式）。
- **D-08 触摸（已归档）**：v0.2.1-v0.2.3 的 XPT2046 驱动/4 点校准/点按关通知已归档到分支 `archive/touch-ui-v0.2.3`，当前 v0.3.2 不启用触摸。
- **D-12 屏上 WiFi/状态 UI（已归档）**：v0.2.3 的右上角 WiFi 按钮、状态菜单、扫描/键盘/NTP 页面已归档，当前版本已移除。
- **D-09 OTA**：设备在 STA 连网后启动 HTTP 服务（`GET /` 版本、`POST /ota` 上传，`Update` 库写备用 app 分区，成功后重启）；双 app 分区；上传失败不切换（旧固件继续运行）；自动回滚未做（需手动重刷）。配网门户与设备 HTTP 共用 80 端口、互斥启停。
- **D-10 统计**：收包数、fps、丢包、RSSI、heap 上报给主机并在设置页显示。
- **D-11 可靠性**：看门狗；WiFi 断开重连；主机重启后 ≤10s 自动恢复。
- **D-13 设备 HTTP 配置/重启**：STA 下 `GET/POST /config`（读取/更新主机地址与设备名，写 NVS 并立即重连 WS）、`POST /reboot`（先回包 400ms 后重启）、`POST /ota`。
- **D-14 瓦片合并/JPEG 视频**：连续同行瓦片合并宽 `pushImage`（固定行跨度暂存，行优先紧凑输出）；二进制 type=0x03 整帧 JPEG 用 LovyanGFX `drawJpg` 解码。

### 5.2 Host Agent（H）——同一代码库，Windows / Linux

**共同**

- **H-01 形态**：**Windows 与 Linux 完全同形态——单个可点击的托盘可执行文件**（PyInstaller 打包，双击运行、托盘图标；**不依赖 systemd 等后台服务**）。启动后内置 HTTP/WebSocket 服务（默认 `:8098`），**所有平台的二进制都支持浏览器 Web 管理台**（管理入口统一，托盘只做快捷方式）。Linux 可选放一个 `.desktop` 到 `~/.config/autostart` 做用户级开机自启；无桌面环境用 `--no-tray` 前台跑服务/API/通知。配置：运行目录下的 `deskcast.json`（首次启动生成，记录 ESP32 地址、fps；随目录迁移）。
- **H-02 Web 控制台**（默认 `0.0.0.0:8098`，可选 token）：设备列表/状态、投屏源选择 + 预览、开始/停止、通知测试/历史、设置、日志、屏幕方向（旋转/镜像）；固件烧录走脚本，不在 Web 控制台。
- **H-03 投屏源（Web 控制台里选择/管理）**：
  - 桌面/显示器：Web 控制台列出所有显示器和当前打开的窗口；选择显示器后截屏预览、拖框选区；「控制连接哪些窗口或桌面」都在网页里完成。
  - 区域：在截图预览上框选 480×320（或任意区域等比缩放）；多显示器、DPI 感知坐标。
  - 窗口：Web 控制台列出可见顶层窗口（Linux X11 用 `xdotool`，Windows 用 `pywin32`），选中后按窗口当前几何用 `mss` 跟随抓取并缩放到 480×320；窗口被遮挡时抓到上层内容。WGC 抗遮挡抓取（Windows）与 Wayland portal 列为后续增强。
- **H-04 画面管线**：抓帧 → 缩放到 480×320（BICUBIC；1:1 区域/窗口文字最清楚）→ 默认 auto：小变化（≤90 块瓦片）发 16×16 差分瓦片，`pack_tiles` 连续同行打包 ≤16 块/消息（约 8.2KB）；大变化（滚动/翻页/视频）整帧 JPEG（质量优先：默认 q55、优先 ≤10KB、下限 25、硬上限 14.8KB）；静止零流量；连接/切回瓦片时发全屏 keyframe。
- **H-05 节拍与上限**：源抓取 1–30fps（Web 预设 10/15/20/30），默认 10；JPEG 视频模式高变化全屏实测约 7–8fps（受 27MHz SPI 整屏刷新限制）。
- **H-06 通知入口**：
  - **API**：`POST /api/notify`（title/body/app/priority/ttl/sound）；
  - **CLI**：`deskcast notify ...`、`deskcast status`；
  - **Linux 系统通知**：监听 session D-Bus `org.freedesktop.Notifications` 的 `Notify`（dbus-monitor/gdbus 或 python-dbus），解析 app_name/summary/body 转发，去重限速；
  - **Windows 系统通知**：`UserNotificationListener` 需要 MSIX 包身份 + `userNotificationListener` 受限能力 + 用户在系统设置授权（P1 技术验证）；未完成前用 API/CLI + 托盘气泡 + 集成脚本覆盖（P0）。
  - 通知历史最近 N 条；勿扰开关；暂停开关。
- **H-07 连接管理**：WS 服务端 `/ws/device`；设备 hello 登记；每设备保留一条连接；心跳 10s；设备按键/关闭事件回传。
- **H-08 安装/防火墙**：两端都是绿色单文件，下载即用；Windows 首次运行提示或提供 `netsh` 放行 8098 TCP / 8099 UDP；Linux 给出 `ufw`/`firewall-cmd` 放行提示（或直接 `--no-firewall-check`）；不需要安装脚本/服务。
- **H-09 多设备（P1）**：一个 Agent 接多块屏；v1 保证 1 块稳定。
- **H-10 安全**：仅局域网；token 鉴权；不连外网；投屏默认手动启动，不自动开机即投。
- **H-11 设备地址配置**：控制台填 ESP32 地址 → 主机经设备 HTTP `POST /config` 下发本机地址:端口 → 设备保存 NVS 并重连 WS；配置持久化到当前目录 `deskcast.json`。
- **H-12 设备信息/重启**：`GET /api/device/info` 读取设备 `/config`（名称/固件/IP/回连主机/配网热点名）；`POST /api/device/reboot` 重启设备。
- **H-13 编码模式**：`POST /api/encoding` 在 auto（默认）/ tiles（最清晰）/ jpeg（视频）间切换并持久化；Web 控制台下拉选择；选 auto/jpeg 自动提示 FPS 30。
- **H-14 Windows 窗口枚举**：`pywin32` 纳入依赖与 CI 校验；`EnumWindows` 过滤工具窗口/挂起 UWP/最小化/过小窗口，DWM 扩展边框 + DPI 感知；缺依赖明确报错。

**平台适配**

| 能力 | Windows（Win10 22H2 x64 基线） | Linux（X11 / Wayland） |
|---|---|---|
| 抓屏 | mss（随窗口几何/区域） | X11：mss；Wayland：暂不支持（后续 portal） |
| 窗口列表/抓窗 | pywin32 枚举 + 窗口几何 + mss；WGC 抗遮挡待做 | X11：xdotool 枚举/几何 + mss；Wayland 待做 |
| 通知监听 | P1 MSIX + UserNotificationListener（STA + 消息泵） | session D-Bus `org.freedesktop.Notifications` |
| 托盘/自启 | pystray 托盘单 exe + 开机自启 | pystray 托盘单文件（双击运行，不依赖 systemd）；可选 `~/.config/autostart/*.desktop` 自启 |
| 无桌面环境 | — | headless：仅通知/API 可用，抓屏项禁用（可配合 Xvfb 做区域抓屏测试） |

### 5.3 Web 控制台（W）

- W-01 首页：设备在线状态（IP/RSSI/固件/fps/heap）、投屏预览、开始/停止、通知测试框。
- W-02 投屏源：显示器/桌面/窗口列表（可管理要连接的目标）、框选、实时预览、fps/带宽/延迟统计。
- W-03 通知：发测试、历史、勿扰、系统监听开关（可用时）。
- W-04 设置：端口、token、fps 上限、瓦片大小、亮度、设备名、本机 IP 列表。
- W-05 固件：设备信息、重启设备（烧录走脚本/设备 `/ota`，Web 控制台不提供上传）。
- W-06 日志：最近日志实时查看。
- **W-07 跨平台统一 Web 管理**：Windows / Linux 及未来其他平台的二进制启动后**都内置同一套 Web 管理台**（默认 `http://<主机IP>:8098`）；在浏览器里查看设备状态、选择/切换要投的显示器、桌面区域或窗口、发送通知、查看日志与设置、调整屏幕方向。托盘图标只是打开 Web 管理台的快捷入口。
- **W-08 API 文档页**：控制台可跳转到 `/api-docs`，列出通知推送、投屏源、屏幕方向、设备连接、状态日志、WebSocket 协议与调用示例。
- **W-09 亮色 / 暗色主题**：切换并记忆偏好，默认跟随系统 `prefers-color-scheme`。
- **W-10 操作反馈与实时预览**：应用投屏/连接/重启/通知/切换编码/屏幕方向等操作右下角 toast 成功失败提示；显示器截图与窗口实时预览每 2 秒自动刷新（拖拽时暂停截图刷新）；选中窗口在截图高亮并显示预览。
- **W-11 设备与网络面板**：ESP32 地址/连接应用/刷新设备信息/重启/BOOT 配网步骤/配置路径。

### 5.4 协议（P）

- **P-01 传输**：WebSocket `ws://<host>:8098/ws/device?token=...`；文本帧 JSON 控制；二进制帧瓦片。
- **P-02 握手**：device→`hello {proto, fw, w, h, pixel_format, heap, rssi, caps}`；host→`hello_ack {session, brightness, tile_size, fps_cap}`。
- **P-03 瓦片二进制（草案）**：`[u8 type=1][u8 fmt][u16 seq][u16 count]` + count × `[u16 tile_idx][u16 x][u16 y][u8 w][u8 h][payload]`；payload：RGB565 2B/px 或 RGB666 3B/px。单帧 ≤8KB 分片；含 seq 与丢帧检测。
- **P-04 通知**：`{"type":"notify","id","app","title","body","ttl":8000,"priority":"normal|high","sound":"ding|alert|none"}`；设备回 `notify_ack {id, action}`。
- **P-05 控制**：`proj_start/proj_stop`、`set_brightness`、`refresh_rect`（设备请求重发区域）、`keyframe`（全屏重发）、`ping/pong`。
- **P-06 发现**：UDP 广播 `DESKCAST_DISCOVER`（8099）→ Agent 回 `DESKCAST_OFFER {name, ip, port, need_token}`；mDNS `_deskcast._tcp` 备选。
- **P-07 版本化**：hello 带协议版本；不兼容拒连并提示。

## 6. 设备界面与交互

- **待机页**：大时钟 + 日期 + 主机名/IP/RSSI；最近通知可停留。
- **投影页**：全屏投影；细状态条可自动隐藏。
- **通知浮层**：顶部/底部卡片（可设），一次 1 条 + 排队；app + title + body（2–3 行）+ 时间；高优先级提示音 + 高亮边框。
- **设置页**：IP、主机、RSSI、heap、版本、亮度；BOOT 长按进入/退出。
- **按键**：短按关通知/翻页；长按菜单/重连。

## 7. 非功能指标

| 项 | 目标 |
|---|---|
| 更新延迟 | 小区域更新捕获→显示 ≤300ms（目标 200ms）；通知 ≤500ms |
| 刷新率 | 全屏全变 ≥8fps（ILI9488 RGB666@40MHz 理论上限 ~11fps，实测为准）；小区域 ≥15–20fps；静止 0 流量 |
| 带宽 | 静态 <1KB/s；打字 <200KB/s；整屏滚动不超 WiFi 实测上限 |
| 稳定性 | 24h 运行；断连重连 ≤10s；无泄漏；看门狗不误触发 |
| 资源 | ESP32 空闲 heap ≥60KB（目标）；Agent 空闲 CPU <2%，投影时 <10% 单核；Windows 内存 <200MB |
| 安装 | Windows 双击 exe；Linux `chmod +x` 后双击/运行单文件；无需 systemd、无需虚拟显示驱动 |
| 安全 | LAN only；token；不自动投屏 |

## 8. 网络要求（同局域网）

- ESP32 仅 **2.4GHz** WiFi；电脑与 ESP32 必须同一 LAN/子网（如 `192.168.x.0/24`）；AP 不开客户端隔离；跨 VLAN 要放行。
- Agent 入站：TCP 8098（HTTP+WS）；UDP 8099（发现，可关）。
- 建议给 ESP32 与主机做 DHCP 保留；支持手动填 IP:端口，不依赖组播；主机多网卡时控制台列出所有 LAN IPv4。
- 局域网 token（首次生成可改）；仅家庭/实验室网使用。

## 9. 技术选型

- **固件**：PlatformIO + Arduino + LovyanGFX（SPI DMA）+ WebSocket client + 设备 HTTP server；4MB Flash 使用自定义分区表（OTA 双 app 各 1.875MB，`firmware/deskcast_device/partitions.csv`）。
- **主机**：Python 3.10+，FastAPI/uvicorn + WebSocket + Pillow/numpy 分块；抓取/通知按平台适配；Web 控制台为内置静态页。
- **详细实现对照与设计思路**：见 [implementation.md](implementation.md)；开发、编译、烧录、发布与排障见 [development.md](development.md)。
- **打包**：Windows 与 Linux 都用 PyInstaller 打**单文件托盘可执行**（Linux 无需 systemd；Windows 可选 MSIX 变体用于系统通知监听）。

## 10. 验收标准（v1）

1. 烧固件 → 配网 → 连上 Agent → 待机页显示时钟 + 主机名。
2. Web 端选 480×320 区域 → 小屏实时显示；静止 5 分钟无持续流量；打字/光标更新 ≤300ms；整屏滚动 ≥8fps（记录实测）。
3. curl/CLI 发通知 → 500ms 内弹窗 + 提示音（若接喇叭）→ 超时/BOOT 关闭 → 投影恢复无花屏。
4. Linux 桌面通知可转发；Windows 系统通知若 MSIX 验证通过则转发，否则 API/CLI 可靠。
5. 拔 WiFi / 重启 Agent → 10s 内自动恢复；断电重启自动回连。
6. Windows 与 Linux 各跑一次全流程，安装包可用。
7. 连续 24h 不崩、heap 稳定。

## 11. 里程碑

- **M0 硬件点亮**（1–2 天）：刷测试固件 → 读 panel ID（ILI9488/ST7796）→ 测 SPI 20/27/40MHz → 测经典 ESP32 WiFi TCP 吞吐 → 喇叭试音。
- **M1 最小闭环**：协议 + 固件瓦片渲染 + Linux Agent（X11）区域投影，跑出实测 fps/延迟。
- **M2 Windows Agent**：WGC 窗口/区域、托盘、控制台、打包。
- **M3 通知**：API/CLI + Linux D-Bus + Windows MSIX 验证 + 提示音 + 历史。
- **M4 产品化**：配网/发现/OTA/亮度/24h 测试/安装包/文档。
- **M5 可选**：触摸点击、多设备、多主机自动切换、RLE/Hextile 压缩、S3 升级。

## 12. 范围外 / 后续

- 触摸反控键鼠（未来：XPT2046 点击映射主机窗口坐标，需权限与坐标设计）。
- 多屏同时、手机 App、公网穿透、音频流/音乐、语音、视频硬解、虚拟显示驱动。

## 13. 待确认

1. 屏驱动 IC（读 ID 即可）与绿板型号（拍照/丝印）→ 决定接线与提示音。
2. Windows 测试机是否为 6.6 宿主机（Win10 22H2）？是否接受 MSIX 安装做系统通知监听？
3. 项目名/目录：DeskCast（可改）。
