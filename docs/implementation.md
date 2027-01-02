# DeskCast 实现说明（需求 → 实现 → 设计思路）

日期：2027-01-02 ｜ 版本：v0.4.2 ｜ 对应需求：[requirements.md](requirements.md) ｜ 接线：[wiring.md](wiring.md) ｜ 开发/发布：[development.md](development.md)

本文说明：**为什么这样做**、**需求落在哪些代码里**、**当前完成度与验证结果**。

## 0. 当前状态快照（v0.4.2）

- 硬件：ESP32 30-pin（ESP32-D0WD-V3，4MB Flash，无 PSRAM）+ 3.5 寸 480×320 ILI9488 SPI TFT（默认 SPI 40MHz，实测整屏写入 94–95ms；80MHz 实测 49ms 但 GRAM 校验失败，未启用；27MHz 兜底约 140ms）。触摸引脚已接线但 **v0.3.5 固件不使用**。
- 固件（`firmware/deskcast_device`，Flash 69.6% / 1.875MB app 分区，RAM 20.3%，版本 `v0.3.5`）：
  - 2.4G WiFi STA（NVS 保存 ssid/pass/host/port/name；编译期默认值来自可选 `secrets.h`，仅本地开发用）
  - **BOOT 长按 2.5s 配网门户**：`DeskCast-XXXX` 开放热点 + `http://192.168.4.1` 响应式页面（2.4G 扫描去重排序、密码显示/隐藏、手动 SSID、连接进度/结果）；新配置先放 RAM，**STA 连接成功后才写入 NVS**，失败/取消保留旧 WiFi；成功后保留热点约 1.8 秒再关闭
  - WebSocket 客户端（Links2004，服务端 ping，无客户端心跳）：16×16 RGB565 瓦片（type=0x01）按行合并为宽 `pushImage`；JPEG 整帧（type=0x03）用 `drawJpg` 解码（视频模式；proto 2 支持 fmt=1 裁边帧）
  - 中文通知浮层（`efontCN_16`，顶部 96px）：超时 / BOOT 短按关闭 → `notify_ack` + `refresh_rect`
  - 设备 HTTP（STA :80）：`GET /`、`GET/POST /config`（主机地址/改名）、`POST /reboot`、`POST /ota`（Update 库写备用分区）
  - 串口调试命令：`status`（含 `spi=...Hz` 与 JPEG 绘制耗时 `drawLast/Avg/Max`）、`spitest`（写满屏图案后 MISO 读回 GRAM 校验，`bad=0` 表示 SPI 信号可靠）、`portal` / `reboot`
- 主机端（`host/deskcast_host`，版本 `0.4.2`；固件 `v0.3.5`）：
  - FastAPI + WebSocket `/ws/device` + 内嵌 Web 控制台 `:8098` + 独立 API 文档 `/api-docs`
  - 源：测试画面 / 显示器区域（mss）/ 按窗口跟随抓屏（X11 `xdotool`、Windows `pywin32` + DWM 扩展边框 + DPI 感知）
  - Web 控制台：设备与网络（ESP32 地址、连接/应用、设备信息、重启、BOOT 配网步骤、配置文件路径、屏幕方向 0/90/180/270° + 水平/垂直镜像）、显示器截图每 2s 自动刷新、窗口下拉 + 截图上高亮 + 窗口实时预览每 2s 刷新、拖拽框选、FPS 预设、视频模式开关、通知、日志、亮/暗主题、操作 toast 提示；固件烧录不在 Web 控制台（脚本/设备 `/ota`）
  - 编码：瓦片模式（清晰）/ JPEG 视频模式（`POST /api/encoding`，画质优先，默认 q90，自适应降质量保证 ≤15.3KB，局部 ROI 补丁）
  - 配置文件 `deskcast.json`（当前执行目录）：`device_address`、`fps`、`encoding`、`jpeg_quality`
  - 单元/接口测试 24 项通过；GitHub Actions CI（固件构建 + pytest + Linux/Windows 单文件，Windows 校验 `win32gui`）
- **触摸 UI 已归档**：v0.2.3（XPT2046 驱动、4 点校准、屏上 WiFi 菜单/键盘/NTP 状态页）完整保存在分支 `archive/touch-ui-v0.2.3` / tag `v0.2.3`；当前版本移除全部触摸代码和右上角按钮。

## 1. 设计思路

### 1.1 定位：窗口/区域副屏 + 通知

经典 ESP32 没有 USB-OTG 和 PSRAM，做不了流畅的通用第二显示器；实用形态是 **1:1 投一个 480×320 的窗口/区域** + **中文通知浮层**。不做资源看板、语音、视频播放器。

### 1.2 瓦片增量与行合并

- 480×320 分 30×20 = 600 个 16×16 瓦片（RGB565，512B/块）；主机 `tile_diff` 只发变化块，静止零流量。
- 新连接先发 600 块 keyframe（309,000B 像素数据）；`tiles.py::pack_tiles` 把同行连续瓦片排成 run，每条 WebSocket 消息最多 16 块（约 8.2KB，低于 ESP32 WebSocket 15KB 上限）。
- 固件 `handleTiles()` 把连续瓦片按**固定行跨度 16 块**写入 `stageBuf`（避免 run 变长时已写入瓦片的行距被改变），run 结束时把 16 行紧凑拷到 `runBuf` 再一次性 `pushImage`（最多 16 块=256×16），显著减少 SPI 窗口命令。直接按瓦片顺序拼接或按变化行距写入都会造成宽图错位/花屏（v0.3.2 修复）。
- 主机 `MAX_TILES_PER_MSG=16`，keyframe 40 条消息。

### 1.3 视频模式（JPEG）

- 大范围高变化画面（视频/动画）走瓦片会发送 ~309KB/帧；ESP32 lwIP 默认 TCP 接收窗口只有 5760B，叠加 2.4G 高延迟时 TCP 吞吐受限（实测有效 ~60KB/s，整帧瓦片约 1fps）。
- 质量策略（v0.4.1 起，画质优先）：默认 JPEG 质量 90（上限 90），从请求质量每档降 5，优先 ≤15KB，单帧硬上限 15.3KB（ESP32 WebSocket 15,360B 内留余量，fmt=1 头 12B）；若高画质档超限自动逐档降低到能装入单帧；旧配置中遗留的 `jpeg_quality:55`（无 `quality_policy:2` 标记）自动升级到 90。实测 480×270 局部动画帧 q90 约 9.0–9.2KB（q55 约 5.0–5.2KB）。
- 自动模式（v0.3.2 起默认；v0.3.6/v0.4.0 修正）：主机对每帧算变化瓦片数，≤90 块走瓦片（文字清晰、小更新低流量）；>90 块（滚动/翻页/视频）改走 JPEG；进入运动期保持 `AUTO_JPEG_HOLD_S = 1.5s`，期间不再混入局部瓦片。proto 2 设备下若变化瓦片的 16px 对齐外接矩形面积 ≤ 内容区面积 60%，只发送该矩形的 `fmt=1` 局部 JPEG 补丁（`ROI_MAX_AREA_RATIO=0.6`），只重绘变化区域；外接矩形过大回退裁边整帧 JPEG；换源/重连/改方向后首帧仍整屏清屏。全屏高变化视频仍受 SPI 写入时间限制（480×270 约 83ms）。
- 二进制消息 `[0x03, 0, seq_lo, seq_hi] + JPEG`（整屏）；proto 2 追加 `fmt=1`：`[0x03, 1, seq_lo, seq_hi, x,y,w,h(u16×4)] + JPEG`（只绘制内容矩形）。固件 `lcd.drawJpg()`（LovyanGFX 内置 TJpgD，~3.9KB 工作池）整帧解码直写，外层 `startWrite/endWrite` 批处理事务。实测全屏高变化基准约 6–8fps（受 2.4G 延迟/TCP 窗口影响；40MHz SPI 整屏上限约 10fps），数据量约 9–11KB/帧。
- 主机端编码模式三种：`auto`（默认，小变化瓦片/大变化 JPEG）、`tiles`（强制瓦片，最清晰）、`jpeg`（强制 JPEG）；API `/api/encoding` 与 Web 控制台下拉可随时切换；切回瓦片时主机自动重发全屏 keyframe。

### 1.3.1 低延迟发送（v0.4.2）

- 发送循环不再“发出去就算”：每轮先 `_wait_ws_ready()` 等上一帧从用户态写缓冲与内核 TCP 发送队列排空（Linux `TIOCOUTQ ≤4KB`，上限 1s），再读取 `latest_img/latest565` 编码发送；
- 连接建立时把 WebSocket transport 写缓冲高/低水位设为 8KB/4KB、`SO_SNDBUF=8KB`、`TCP_NODELAY`，避免默认 64KB 缓冲堆 5–7 帧；
- 编码期间若 `frame_id` 已前进（新帧到达），丢弃刚编码的帧并重新编码最新帧；等待/反压期间产生的中间帧直接丢弃，绝不排队；
- 设备 `status` 回传时计算 `backlog=(tx_seq - 设备 seq)` 暴露在 `/api/status`；实测自动模式全屏视频稳定 **backlog=1**，用较低帧率（2.4G 下全屏 q90 约 3–5fps）换取最低延迟；局部 ROI 帧更小，帧率可到 10–15fps。

### 1.4 WebSocket + 自定义协议

- 单条 `/ws/device`：文本 JSON（控制/通知/状态）+ 二进制帧（0x01 瓦片、0x03 JPEG）。
- 设备 → 主机：`hello`、`status`（5s）、`notify_ack`、`refresh_rect`。
- 主机 → 设备：`hello_ack`、`notify`、二进制画面。

### 1.5 通知浮层

- 浮层固定占顶部 96px（6 行瓦片）；浮层期间设备跳过该区域瓦片/JPEG 帧。
- 超时/BOOT 短按关闭后发 `notify_ack` + `refresh_rect(0,0,480,96)`，主机补发 180 块，画面恢复。
- 中文字体 `efontCN_16`，标题用 1px 双画伪粗体，正文按像素宽度 UTF-8 换行。

### 1.6 BOOT 配网门户（v0.3.2 完善）

- 仅由 **长按 BOOT 2.5s**（或串口 `portal`）触发；连接失败只每 10s 重试 STA，不自动开热点。
- `startPortal()`：停止设备 HTTP/WebSocket 并断开 STA（避免扫描被推流干扰），切 `WIFI_AP_STA` 开 `DeskCast-XXXX` 热点（无密码，192.168.4.1），启动 DNSServer 全劫持 + WebServer 门户，异步扫描 2.4G。
- 页面：响应式卡片 + 深浅色；网络下拉（按信号排序、去重、最多 24 个）、手动 SSID、密码显示/隐藏、主机 IP/端口/设备名、连接中进度条、成功/失败提示。
- **NVS 保存策略**：`POST /save` 只把新配置放入 `pending*` RAM 并尝试 `WiFi.begin`；`loop()` 检测到 STA 获得 IP 后才 `saveConfig()` 写入 NVS（ssid/pass/host/port/name），随后页面显示「已连接 IP」，热点保留 1.8s 供手机轮询 `/status` 后关闭；超时 15s 失败时清空连接但 **不覆盖旧 cfg/NVS**，页面提示旧配置保留；再次重启仍连旧 WiFi。已实测：错误密码失败后旧配置不变；正确保存后烧录无 `secrets.h` 的干净固件并复位，设备仍能凭 NVS 连接 WiFi 与主机。
- 关闭门户 `closePortal()`：连上 WiFi 启动设备 HTTP + WebSocket；未连上则用旧 NVS 配置 `WiFi.begin` 重连；门户空闲 10 分钟自动关闭。

### 1.7 设备地址配置与配置文件

- 主机端 `POST /api/device/connect`：校验地址 → UDP 路由探测本机 LAN IP → 请求设备 `POST /config {"host","port"}` → 设备写 NVS 并立即重连 WS（`requestWsReconnect`）。
- 设备 `GET /config` 返回 `device/fw/name/host/port/ip/ap`；`POST /config` 支持可选 `name`；`POST /reboot` 先回包 400ms 后重启（避免响应未刷出就断开）。
- `deskcast.json` 位于启动时当前目录；`settings.py` 原子写入；记录设备地址、fps、编码模式与 JPEG 质量。

### 1.8 Web 控制台与 API 文档

- 纯原生 HTML/CSS/JS，无外部 CDN；`style.css` CSS 变量双主题，`theme.js` 无闪烁切换并记忆 localStorage。
- `/api-docs` 覆盖通知、投屏源、编码、屏幕方向、设备连接/信息/重启、状态日志、WebSocket 协议、设备 HTTP 与 curl/Python/JS 示例，代码块可复制。
- 显示器截图与窗口预览每 2 秒自动刷新（拖拽时暂停截图刷新）；选中窗口在截图上画橙色虚线框；窗口列表加载失败显示具体原因（如 Windows 缺 pywin32）。
- 所有操作（应用投屏、连接设备、重启、发送通知、刷新窗口/设备信息、切换编码、屏幕方向）即时在右下角 toast 提示成功/失败，不只看日志。
- v0.3.4：窗口列表未变化不重建下拉；日志保留滚动并支持复制；通知/设备 JSON 仅在变化时更新；区域框选 Pointer Events；窄屏表格横向滚动与目录高亮。
- v0.3.5：等比缩放 letterbox；0/90/180/270° 旋转 + 水平/垂直镜像（横竖屏动态 600 瓦片网格）；控制台移除 OTA；通知关闭整屏刷新 + JPEG 质量优先策略修复残影。
- v0.3.6：自动模式运动期锁定整帧 JPEG（1.5 秒保持），消除 JPEG 与局部瓦片交替的条带闪烁/残影；强制 JPEG 静止不空转；换源重置瓦片基线。
- v0.3.7：JPEG 编码启用最优 Huffman 表（同画质体积约 -12–18%）；断线日志补关闭码。
- v0.3.8：固件 v0.3.4 支持裁边 JPEG（proto 2，480×270 等有效内容区跳过黑边）与 15 秒 WS 读超时（`-DWEBSOCKETS_TCP_TIMEOUT=15000`）；主机实现 `fit_rect` 裁边发送。
- v0.4.2：低延迟最新帧发送（最多 1 帧在途 + 丢旧帧 + 写缓冲/SO_SNDBUF 收紧；backlog 指标；实测 backlog=1，帧率换延迟）。
- v0.4.1：JPEG 默认 q90、优先 ≤15KB、硬上限 15.3KB，旧配置 q55 自动升级；Web 切换编码不再覆盖质量。
- v0.4.0：自动模式局部 JPEG 补丁（ROI）：变化瓦片 >90 且 16px 对齐外接矩形 ≤ 内容区 60% 时只发该矩形 `fmt=1` JPEG，只重绘变化区；新增 ROI 回归（23 passed）。
- v0.3.9：Web 重启确认改自定义模态弹窗；新增文档导航、CONTRIBUTING、交接速览与发布清单。
- v0.3.5 固件（主机 v0.4.2）：增加 `SPI_WRITE_HZ` 编译覆盖、`spitest` GRAM 读回自检与 JPEG 绘制耗时统计。80MHz 深度测试实测写入 49ms（40MHz 为 94ms）但 GRAM 153,600 像素中 153,583 不一致（99.989%），判定当前硬件/杜邦线不可靠，**默认保持 40MHz**；60MHz 请求被分频舍入回 40MHz（write_ms 不变）。

### 1.9 Windows 窗口选择（v0.3.2 修复）

- **根因**：Windows 版 exe 此前未安装 `pywin32`，`sources.py` 在 `win32gui is None` 时直接返回空列表且不报错 → 页面显示「没有可选窗口」。
- **修复**：`requirements.txt` 增加 `pywin32>=306 ; sys_platform == "win32"`（CI Windows 构建前验证 `import win32gui`）；缺依赖时抛出明确 `SourceError`。
- **枚举**：`EnumWindows` + `IsWindowVisible` + 非最小化 + 跳过 `WS_EX_TOOLWINDOW` + `DWMWA_CLOAKED` 过滤 UWP 挂起窗口 + 过滤过小/系统窗口；坐标用 `DwmGetWindowAttribute(DWMWA_EXTENDED_FRAME_BOUNDS)` 去阴影；进程启动设置 DPI 感知，保证窗口坐标与 mss 抓屏一致。
- **使用方式**：Web 控制台「窗口」下拉选目标 → 点「投此窗口」（或选「窗口」单选框后点「应用投屏」）；主机每帧按窗口当前几何（Linux 缓存 0.25s，减少 xdotool 开销）用 mss 抓屏并缩放到 480×320；被遮挡时抓到的是上层画面（WGC 抗遮挡未做）。

### 1.10 抓屏与缩放

- `RegionSource`/`WindowSource` 用 mss 抓取，缩放到 480×320（BICUBIC 抗锯齿）；截图预览用 LANCZOS。
- 裁剪整页 1080p 到 480×320 后小字会小到不可读，这是 480×320 物理分辨率的固有限制；要看清文字应框选约 480×320 的区域/窗口（1:1）。

### 1.11 性能与网络注意点

- 实测测试主机 ping ESP32 平均 80–125ms、偶发丢包；lwIP TCP 接收窗口 5760B 使瓦片模式满屏高变化只有 ~1fps；有线+无线双网卡同网段也会影响路径（测试时关闭备用无线后延迟下降）。
- 结论：静态/文字用瓦片；视频用 JPEG 模式；2.4G 环境尽量让 ESP32 与路由器之间无遮挡、少干扰、单一网段。

### 1.12 投屏性能与压缩方案（调研与取舍，v0.3.2）

**目标**：静态/文字页面刷新自然、不花屏；视频窗口尽量流畅（在 2.4G + ESP32 400KB RAM 内），且 3.5 寸屏上画质足够。

**瓶颈测量**（480×320，ILI9488 27/40MHz）：
- ILI9488 走 SPI 只支持 18-bit 色（3B/px），整屏 460,800B；27MHz 约 140ms（7fps），40MHz 约 92ms（10fps）——这是全屏更新的硬上限。
- ESP32 Arduino lwIP 默认 `TCP_WND=5760B`；测试环境 2.4G 到设备 ping 平均 80–125ms（偶发丢包）。TCP 有效接收吞吐约 60–120KB/s，满屏瓦片（309KB/帧）只有约 1fps。这是网络/协议栈瓶颈，不是渲染：设备端瓦片合并后 16 块消息渲染仅 ~3.8ms（600 块约 150ms）。
- 主机双网卡同网段会造成路径不对称/窗口停顿加重；单网卡明显改善。

**方案对比**：

| 方案 | 每帧数据（满屏高变化） | 优点 | 缺点 / 结论 |
|---|---|---|---|
| 原始整帧 RGB565 | 307KB | 无解码 | TCP 完全扛不住 |
| 16×16 瓦片差量（RGB565） | 静止 0；小变化几十~几百 B；满屏 309KB | 文字 1:1 清晰、局域网静态零流量、实现简单 | 满屏/大滚动受 TCP 窗口限制；适合静态/文字（默认） |
| 行合并宽 `pushImage` | 同瓦片 | 600 次调用→40 次消息/绘制，渲染 ~150ms | 需固定行跨度暂存再紧凑拷贝（v0.3.2 修复行距变化导致的错位/残影） |
| JPEG 4:2:0 整帧（LovyanGFX TJpgD） | 9–11KB（约 30× 压缩） | 2.4G 下可达 6–8fps；全屏整帧无残影；解码池仅 3.9KB | 文字/细线有损，不用于静态页面；"视频模式"显式开启 |
| PNG/RLE 无损压缩 | 视内容 | 无损 | 视频几乎压不动，CPU/RAM 占用高，收益低；不做 |
| WebP / HEVC / H.264 | 更小 | 压缩率高 | ESP32 无硬件解码、库和 RAM 不现实；不做 |
| UDP 快路径 / 加大 lwIP TCP 窗口 | — | 可突破 TCP 5760B 窗口与延迟限制 | 需重编 Arduino 预编译 lwIP 或切 IDF（窗口 64KB），UDP 需丢包/重传/时序设计；列为后续研究方向 |

**取舍**：默认瓦片模式保证页面文字清晰；视频/大变化走 JPEG：默认 q90、优先 ≤15KB、硬上限 15.3KB（WS 单帧 15,360B 内留余量，`optimize=True`），局部变化用 `fmt=1` ROI 补丁；SPI 默认 40MHz（实测可靠上限，80MHz 当前硬件校验失败，见 §1.12 与开发指南 §4.6），若长杜邦线在 40MHz 出现花屏/不稳定可降到 27MHz。`1080p→480×320` 小字看不清是物理分辨率问题，需投 480×320 区域/窗口（1:1）。

## 2. 架构图

```
┌──────────────────── 主机（Windows / Linux，同一套 Python 代码）────────────────────┐
│  单文件可执行（PyInstaller；托盘 pystray / --no-tray 前台服务）                      │
│                                                                                    │
│  ┌──────────── 抓屏源 sources.py ─────────────┐  ┌──────── 通知入口 ────────────┐  │
│  │ PatternSource / RegionSource / WindowSource │  │ POST /api/notify             │  │
│  │ Windows: pywin32+DWM+DPI / X11: xdotool    │  │ CLI notify / Linux D-Bus     │  │
│  └──────────────────┬─────────────────────────┘  └──────────────┬──────────────┘  │
│                     │ PIL.Image (fps ≤ 30)                      │                     │
│                     ▼                                          │                     │
│           ┌────────────────────┐  tiles(0x01) / jpeg(0x03)  ┌──┴─────────────────┐  │
│           │ agent.py            │────────────────────────────▶│ WebSocket /ws/device│  │
│           │ 差分/行合并/JPEG编码 │◀────────────────────────────│ hello/status/ack    │  │
│           │ 设备地址/信息/重启   │  refresh_rect/notify_ack   └────────┬───────────┘  │
│           └─────────┬──────────┘                                       │ HTTP :80      │
│           ┌─────────┴──────────────────────────┐                       ▼               │
│           │ server.py + web/ (控制台/API文档)   │            ┌──────────────────┐      │
│           │ :8098 /api-docs /api/window/preview│            │ 设备 HTTP :80     │      │
│           └────────────────────────────────────┘            │ /config /reboot /ota│   │
└─────────────────────────────────────────────────────────────┴──────────────────┴─────┘
                                    │ WiFi 2.4G LAN（WS：瓦片/JPEG + JSON）
                                    ▼
┌──────────────────────────── ESP32 固件 deskcast_device ────────────────────────────┐
│  WiFi STA（NVS 配置；长按 BOOT 2.5s 开 DeskCast-XXXX 热点 + 192.168.4.1 配网门户）    │
│  配网：新配置 RAM 暂存 → 连接成功才写 NVS；失败/取消保留旧配置                        │
│  WebSocket client（服务端 ping）：0x01 瓦片行合并 pushImage；0x03 JPEG drawJpg        │
│  handleText：notify → efontCN_16 顶部浮层；关闭 → notify_ack + refresh_rect           │
│  设备 HTTP :80：GET /；GET|POST /config；POST /reboot；POST /ota                      │
│  状态：每 5s 发 heap/rssi/rx_tiles/seq                                               │
└────────────────────────────────────────────────────────────────────────────────────┘
```

## 3. 代码结构

```
deskcast/
├── README.md / LICENSE (MIT) / CHANGELOG.md
├── .github/workflows/ci.yml    固件构建 + pytest + Linux/Windows 单文件（Windows 校验 win32gui）
├── docs/ requirements.md / implementation.md / development.md / wiring.md
├── firmware/
│   ├── tft_bringup/            屏幕点亮诊断（ILI9488/ST7796 × invert 轮换）
│   └── deskcast_device/
│       ├── platformio.ini      espressif32@6.13.0, LovyanGFX, WebSockets, ArduinoJson
│       ├── partitions.csv      OTA 双 app 各 1.875MB
│       ├── include/secrets.example.h
│       └── src/main.cpp        配网/设备HTTP/NVS/瓦片合并/JPEG/通知/OTA（中文注释）
└── host/
    ├── requirements.txt (Windows 条件依赖 pywin32) / requirements-dev.txt
    ├── deskcast_main.py / scripts/build_linux.sh / scripts/build_windows.ps1
    ├── deskcast_host/
    │   ├── __init__.py __version__ / __main__.py CLI/托盘/deskcast.json 初始化
    │   ├── agent.py            帧生产、设备会话、瓦片/JPEG 发送、通知、设备地址/信息/重启、OTA
    │   ├── settings.py         deskcast.json 读写
    │   ├── server.py           FastAPI 路由 + WebSocket + 页面/静态资源
    │   ├── sources.py          Pattern/Region/Window + Windows DWM/DPI + xdotool + window_png
    │   ├── dbus_notify.py      Linux 通知监听
    │   ├── pattern.py / tiles.py（tile_diff/pack_tiles/build_msg）
    │   └── web/ index.html / api.html / style.css / theme.js
    ├── tools/test_window.py    480×320 动画测试窗口
    └── tests/test_deskcast.py  21 项 pytest
```

## 4. 需求 → 实现对照

状态：✅ 已实现并验证 ｜ 🟡 部分实现 ｜ ⏳ 未纳入（见 §8）

### 设备端固件（D）

| 需求 | 实现位置 | 状态 / 说明 |
|---|---|---|
| D-01 配网（BOOT 触发） | `main.cpp` `startPortal/closePortal/handlePortal*`、`PORTAL_HTML`、`loop()` 门户状态机 | ✅ 长按 BOOT 2.5s/串口 `portal`；暂停 WS/断开 STA 后开热点；扫描去重排序；**成功后写 NVS、失败保留旧配置**；成功页保留 1.8s；实测错误密码失败+旧配置保留、正确保存+重连、干净固件凭 NVS 重连 |
| D-02 发现/连接 | `setup/loop/startWs` | 🟡 配置 IP 直连 + 断线 3s 重连 + STA 10s 重试；UDP/mDNS 发现 ⏳ |
| D-03 投影渲染 | `handleTiles()`、`wsEvent()`、`runBuf` | ✅ 瓦片行合并宽 `pushImage`（行优先交错修复）；JPEG `drawJpg`；40MHz SPI（80MHz 当前硬件校验失败，`spitest` 可自检） |
| D-04 通知显示 | `handleText()` `showToast/dismissToast` | ✅ 96px 中文浮层、超时/BOOT 短按、遮挡跳过 + `refresh_rect` |
| D-05 声音 | — | ⏳ 喇叭未接 |
| D-06 页面 | `drawStatus()` + 空闲状态 | 🟡 WiFi/WS/配网状态页；无触摸菜单 |
| D-07 按键 | `loop()` BOOT 检测 | ✅ 短按关通知；长按 2.5s 配网；翻页/菜单 ⏳ |
| D-08 触摸 | —（已归档分支 `archive/touch-ui-v0.2.3`） | ⏳ 当前版本不包含触摸代码；v0.2.3 归档保留 |
| D-09 OTA | `setupDeviceHttpRoutes()` `/ota`、`partitions.csv` | ✅ Update 写备用分区并重启；实测通过 |
| D-10 统计 | 5s `status` JSON | ✅ |
| D-11 可靠性 | WiFi 重试 / WS 重连 / 设备 HTTP 随 WiFi 启停 | 🟡 看门狗未加 |
| D-12 设备 HTTP 配置/重启 | `GET/POST /config`、`POST /reboot`、`saveHostConfig` | ✅ 改主机地址/名字、延迟 400ms 重启；端到端实测 |
| D-13 NVS 持久化 | `saveConfig/loadConfig`、`pending*` | ✅ 成功后原子写入；密码保存后重启/换固件仍可连接 |

### 主机端（H）与 Web 控制台（W）

| 需求 | 实现位置 | 状态 / 说明 |
|---|---|---|
| H-01 形态/托盘/单文件 | `__main__.py`、`deskcast_main.py`、`scripts/build_*` | ✅ Linux/Windows PyInstaller；托盘 pystray；`deskcast.json` 生成于执行目录 |
| H-02 Web 控制台 | `server.py` + `web/index.html` | ✅ 设备与网络/预览/框选/窗口/通知/日志/OTA/视频模式/主题 |
| H-03 投屏源 | `sources.py`、`/api/source`、`/api/windows`、`/api/window/preview` | ✅ 测试画面、区域、窗口（Windows pywin32+DWM+DPI；X11 xdotool）；窗口实时预览；Wayland ⏳ |
| H-04 瓦片/编码管线 | `tiles.py`、`agent.py::_send_loop` | ✅ 差分/行合并 16 块/keyframe、JPEG 视频模式、强制刷新区域 |
| H-05 节拍 | `Agent.set_fps`、producer | ✅ 1–30fps，Web 预设 10/15/20/30，保存到配置 |
| H-06 通知入口 | `/api/notify`、CLI、`dbus_notify.py` | ✅ API/CLI；Linux D-Bus 已测；Windows MSIX ⏳ |
| H-07 连接管理 | `agent.py::handle_device` | ✅ hello/status/notify_ack/refresh_rect；同 IP 旧会话清理 |
| H-08 安装/防火墙 | 文档 netsh/ufw 提示 | 🟡 无安装包 |
| H-09 多设备 | `devices` 字典 | 🟡 服务端支持多会话；UI 显示第一台 |
| H-10 安全 | — | ⏳ token 鉴权未做（仅局域网） |
| H-11 设备地址配置 | `agent.configure_device`、固件 `/config`、`settings.py` | ✅ 控制台填 IP 推本机地址→设备 1s 重连；持久化 `deskcast.json`；实测 |
| H-12 设备信息/重启 | `agent.get_device_info/reboot_device`、`/api/device/info|reboot` | ✅ 读取设备 `/config`、重启（400ms 后重启且响应 200）；实测 |
| W-01~W-06 | `web/index.html` | ✅ 状态/预览/源/窗口/通知/日志/OTA；设置页（token/亮度）⏳ |
| W-07 跨平台统一 Web 管理 | `server.py` 内嵌静态页 | ✅ 同一控制台 |
| W-08 API 文档页 | `web/api.html`（`/api-docs`） | ✅ 通知/投屏/编码/设备/OTA/WS/HTTP/示例，复制按钮 |
| W-09 亮/暗主题 | `web/style.css`、`web/theme.js` | ✅ 顶栏切换、记忆偏好、跟随系统 |
| W-10 操作反馈/实时预览 | `web/index.html` toast、2s 定时刷新、窗口高亮与预览 | ✅ 应用投屏等操作 toast；显示器截图/窗口预览每 2s 自动刷新；窗口抓取失败原因显示 |
| W-11 视频模式开关 | 控制台勾选 + `/api/encoding` | ✅ 瓦片/JPEG 切换并写配置 |

### 协议（P）

| 需求 | 实现 | 状态 |
|---|---|---|
| P-01 WS 传输 | `/ws/device`；文本 JSON + 二进制帧 | ✅ |
| P-02 握手 | `hello`（含 `fw`）+ `hello_ack` | ✅ |
| P-03 瓦片/JPEG 帧 | `tiles.py::build_msg/pack_tiles` ↔ `handleTiles`；type=0x03 fmt=0 整屏 / fmt=1 裁边 JPEG ↔ `drawJpg` | ✅ |
| P-04 通知 | `notify` + `notify_ack` | ✅ |
| P-05 控制 | `refresh_rect`；设备 HTTP `/config`、`/reboot`；OTA `/ota` | ✅ |
| P-06 发现 | — | ⏳ |
| P-07 版本化 | hello `proto:2` / `rect:1` / `fw: v0.3.5` | 🟡 版本显示与能力位协商（旧主机 fmt=0 兼容）；不兼容拒绝 ⏳ |

## 5. 协议与 API 速查

### 5.1 WebSocket（`ws://<host>:8098/ws/device`）

设备 → 主机：

```json
{"type":"hello","proto":2,"rect":1,"fw":"v0.3.5","w":480,"h":320,"rotation":180,"fmt":"rgb565","heap":217000,"rssi":-31,"ip":"192.168.1.50"}
{"type":"status","heap":239000,"rssi":-30,"rx_tiles":53000,"seq":755}
{"type":"notify_ack","id":"4d70aeb2","action":"shown"}
{"type":"notify_ack","id":"4d70aeb2","action":"timeout"}
{"type":"refresh_rect","x":0,"y":0,"w":480,"h":96}
```

主机 → 设备：

```json
{"type":"hello_ack","proto":1,"tile":16,"fps":10}
{"type":"notify","id":"4d70aeb2","app":"DeskCast","title":"测试通知","body":"…","priority":"high","sound":"ding","ttl":4000}
```

二进制帧（小端）：

```
瓦片 type=0x01：
u8 0x01 | u8 fmt(0=RGB565) | u16 seq | u16 count | u8 tile_size=16 | u8 reserved=0
count × { u16 tile_index | u8[512] RGB565 }     // tile_index = row*30 + col；≤16 块/消息，同行连续块由设备合并 pushImage

视频 type=0x03：
- fmt=0：u8 0x03 | u8 0 | u16 seq | JPEG bytes（≤ ~15.3KB，整屏）
- fmt=1（proto 2）：u8 0x03 | u8 1 | u16 seq | u16 x,y,w,h | JPEG bytes（仅绘制 (x,y,w,h) 内容矩形）
```

### 5.2 HTTP API（主机，Web 控制台使用）

| 方法 | 路径 | 用途 |
|---|---|---|
| GET | `/` | Web 控制台页面 |
| GET | `/api-docs` | API 文档页（`/style.css`、`/theme.js` 共享静态资源） |
| GET | `/api/status` | 版本、源、在线设备、最近通知、settings、encoding |
| GET | `/api/monitors` / `/api/windows` | 枚举显示器 / 可见窗口（失败带 `error`） |
| GET | `/api/screenshot?monitor=1&max_width=960` | 显示器截图 PNG（带原始/缩放尺寸头） |
| GET | `/api/window/preview?window_id=<id>` | 窗口当前画面 PNG 480×320（失败 503 JSON） |
| GET | `/api/preview` | 当前 480×320 输出预览 JPEG |
| POST | `/api/source` | pattern / region / window 切换（含 fps） |
| POST | `/api/encoding` | `{"mode":"tiles"|"jpeg","quality":90}` 切换编码（quality 可省略保留当前；默认 90） |
| POST | `/api/notify` | 推送通知 |
| GET | `/api/notifications` / `/api/logs` | 历史 / 内存日志 |
| GET | `/api/settings` | 设备地址、监听端口、配置文件路径 |
| POST | `/api/device/connect` | `{address}` → 调设备 `/config` 推本机地址并保存 |
| GET | `/api/device/info` | 读取设备 `/config`（名称、固件、IP、主机、热点名） |
| POST | `/api/device/reboot` | 重启设备 |

### 5.3 设备 HTTP（STA :80）

| 方法 | 路径 | 用途 |
|---|---|---|
| GET | `/` | `{"device":"DeskCast","name":"DeskCast","fw":"v0.3.2"}` |
| GET | `/config` | 名称、固件、host/port、设备 IP、配网热点名 `ap` |
| POST | `/config` | `{"host":"192.168.1.20","port":8098,"name":"DeskCast"}` 保存 NVS 并重连 WS |
| POST | `/reboot` | 先返回 `{"ok":true}`，400ms 后重启 |
| POST | `/ota` | multipart 固件上传，成功后重启 |

配网门户（仅长按 BOOT 后 `192.168.4.1`）：`GET /`、`GET /scan`（去重排序）、`GET /config`、`GET /status`、`POST /save`（表单 ssid/pass/host/port/name；成功连接后才写 NVS）。

## 6. 运行 / 构建 / 测试

```bash
# 固件
export PLATFORMIO_CORE_DIR=~/.platformio
cd firmware/deskcast_device && pio run && pio run -t upload

# 主机端（源码）
cd host
DISPLAY=:99 .venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098

# 测试
.venv/bin/python -m pytest -q tests/test_deskcast.py   # 21 passed

# 单文件
scripts/build_linux.sh        # -> dist/deskcast-host
```

## 7. 验证记录（2027-01-01，v0.3.2）

- **固件构建**：`pio run` 成功，RAM 20.3%，Flash 69.4%；干净固件（无 `secrets.h`）1,370,896B（v0.3.2），二进制中不含 SSID/密码/主机 IP。
- **配网门户**：串口 `portal` 后热点 `DeskCast-XXXX` 出现；测试机无线网卡连接后拿到 192.168.4.2，`GET http://192.168.4.1/` 200（9KB 页面），`/scan` 返回 24 个去重排序网络；**错误密码**保存 → `connecting` → 15s 后 `failed`（提示旧配置保留），`/config` 仍为旧值；**正确密码**保存 → `connected ip=<esp32-ip>` → 约 1.8s 后热点关闭 → 主机 WS 重连在线。
- **NVS 持久化**：门户保存正确配置后，烧录**无 `secrets.h` 的干净固件**并复位，设备凭 NVS 中保存的 WiFi 密钥连接成功（串口 `[DEV] WiFi OK ip=<esp32-ip>`，主机显示 `v0.3.2` 在线，`/config` 仍返回保存的 host/port）。
- **设备 HTTP**：`GET /config` 返回 ap/host/port/name/ip；`POST /api/device/connect` 推地址后设备约 1s 重连；`POST /api/device/reboot` 0.31s 返回 200，设备约 6s 重启并自动重连。
- **窗口/预览**：Xvfb 下 `/api/windows` 列出 Chrome、DeskCast Capture Test、Video Benchmark；`/api/window/preview` 返回 480×320 PNG；控制台截图验证新面板、窗口高亮框、窗口实时预览、亮/暗主题。
- **投屏编码**：全屏高变化 480×320 基准窗口（30fps 源）；SPI 40MHz、质量优先 JPEG、默认 auto（v0.3.2）：
  - 瓦片模式：设备端 16 块消息渲染实测 ~3.8ms/条（600 块≈150ms，SPI 上限 ~6.5fps）；受 2.4G 高延迟（ping 平均 80–125ms）+ lwIP 5760B 接收窗口限制，TCP 有效 ~60KB/s → 满屏约 1fps。
  - JPEG 视频/自动大变化（质量优先，优先 ≤14KB、下限 35）：每帧约 9–14KB，实测持续 **5–8fps**（受 2.4G 延迟/TCP 窗口影响；40MHz SPI 整屏上限约 10fps），设备 heap 稳定 ~216–225KB；auto 模式滚动页面用整帧 JPEG，一帧覆盖整屏，消除逐行从上到下刷屏。
- **测试**：`pytest -q host/tests/test_deskcast.py` → **24 passed**（v0.4.2 新增最新帧丢旧帧回归；v0.4.0 ROI 局部 JPEG 补丁；v0.3.8 裁边 JPEG 协议；v0.3.6 自动模式保持 JPEG 等）。
- **图标（v0.3.3）**：`host/assets/deskcast.ico`（7 个尺寸 16–256）、`deskcast.png`；Linux 单文件 `/favicon.ico`、`/icon.png` 返回 200；Windows exe 经 pefile 检查包含 `RT_ICON` ×7 + `RT_GROUP_ICON`。
- **已知环境问题**：测试机有线+无线双网卡同网段同时启用时，到 ESP32 的 TCP 窗口停顿更严重；关闭备用无线后延迟和吞吐改善。

## 8. 已知限制 / 未纳入 v0.3.2

| 项 | 说明 |
|---|---|
| 触摸 | 当前版本不启用（已归档分支 `archive/touch-ui-v0.2.3`）；wiring.md 保留接线供参考 |
| 1080p 整页文字 | 480×320 物理分辨率下整页 1080p 缩放后小字模糊/不可读，属物理限制；看文字请投 480×320 区域/窗口 |
| 视频帧率 | 40MHz SPI 实测整屏写入约 94–95ms（上限 ~10fps），裁边 480×270 的 `drawJpg` 约 82–83ms；高变化视频受 2.4G/lwIP 限制约 8–13fps；80MHz SPI 实测 49ms 但 GRAM 校验 99.989% 像素错误，不可用；更高需换屏/缩短排线/改接口 |
| 2.4G 网络质量 | ESP32 仅 2.4GHz；本环境 RSSI 强但 ping 延迟 80–125ms/偶发丢包，瓦片大范围更新慢；建议路由器近一点/换干扰小信道 |
| 提示音（D-05） | 喇叭模块未接、型号未确认 |
| Windows 实机验证 | 依赖/枚举/打包已修复并由 CI 校验 `win32gui` 导入；真实桌面的窗口抓取与托盘仍建议用户实机确认 |
| 窗口遮挡抓取 | 按窗口几何 + mss，遮挡时抓到上层画面；WGC 抗遮挡未做 |
| Wayland | 不支持窗口/屏幕抓取（后续 portal） |
| Windows 系统通知 | MSIX + UserNotificationListener 未做（API/CLI/Linux D-Bus 可用） |
| 安全/发现/多设备 | 无 token 鉴权；需手动填 IP；Web 只展示第一台设备 |
| 设备端设置 | 无触摸/设置页；Web 诊断入口保留 |
| OTA 回滚 | 仅双分区切换，无自动回滚 |

## 9. 后续计划

1. Windows 实机回归（窗口枚举/抓取/托盘/单文件），可选 WGC 抗遮挡；
2. 研究更大 TCP 接收窗口（自定义 lwIP/IDF）或 UDP 快路径，提高瓦片模式大面积滚动帧率；
3. Wayland portal 抓屏、Windows MSIX 系统通知；
4. token 鉴权、UDP/mDNS 发现、多设备切换 UI、24h 稳定性测试；
5. 如需触摸功能，从 `archive/touch-ui-v0.2.3` 分支按需取回。

## 10. 仓库与代码约定

- 授权协议：MIT（`LICENSE`）。
- 不提交：私有笔记、`include/secrets.h`、`.venv`、`.pio`、`host/build|dist`、日志、本机备份（见 `.gitignore`）。
- 命名：目录/文件用功能语义名（`tft_bringup`、`deskcast_device`、`deskcast_host`）。
- Python 导入：全部放文件顶部，使用包名绝对导入（`from deskcast_host.tiles import ...`）。
- 注释：关键流程带中文注释（配网/NVS/设备 HTTP/瓦片合并/JPEG/Windows 枚举/Web 交互）。
- 功能变化同步更新本文、`requirements.md`、`development.md`、`CHANGELOG.md`。
