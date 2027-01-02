# Changelog

## v0.4.2 (2027-01-02)

### 低延迟最新帧发送（丢旧帧，不排队）
- `_send_loop` 每轮先等上一帧排空再取最新帧：`_wait_ws_ready()` 要求用户态写缓冲为 0 且内核 TCP 发送队列 ≤4KB（Linux TIOCOUTQ，上限 1s 防卡死）；期间新帧只更新 `latest_*`，不排队
- 连接建立时设置 WebSocket transport 写缓冲高/低水位 8KB/4KB、`SO_SNDBUF=8KB`、`TCP_NODELAY`；编码期间若已有更新帧到达，丢弃刚编码的旧帧并重新编码最新帧
- 设备 `status` 回传时计算 `backlog = (tx_seq - 设备已处理seq)`；实测自动模式全屏视频在途帧稳定 **backlog=1**（改动前 TCP/用户态缓冲可堆多帧），帧率按设备/链路可持续速度（当前 2.4G 环境约 3–5fps，q90 画质优先）换取最低延迟与同步感
- 新增 `test_latest_frame_only_drops_stale_encoding` 回归；pytest 24 项通过
- 固件仍 `v0.3.5`；主机端 `0.4.2`

## v0.4.1 (2027-01-02)

### 画质优先：JPEG 默认 q90 + 15KB 帧预算
- 默认 JPEG 质量从 q55 提升到 **q90**（最高质量档 90），`_encode_jpeg` 优先在不超 15KB 的前提下选最高质量，单帧硬上限从 14.8KB 提到 15.3KB（ESP32 WebSocket 库 15,360B 上限内留余量；fmt=1 头部 12B）；`optimize=True` 保持最优 Huffman 表
- 旧版 `deskcast.json` 中遗留的 `jpeg_quality: 55`（旧界面默认值、无 `quality_policy` 标记）启动时自动升级为 90；Web 控制台切换编码模式不再硬编码写回 q55，保留当前质量设置
- 实测 480×270 局部动画帧 q90 约 9.0–9.2KB（原 q55 约 5.0–5.2KB），同画面体积约 +80% 但画质显著提高；高复杂度帧自动降档到 15KB 内
- 固件仍 `v0.3.5`；主机端 `0.4.1`；pytest 23 项通过

## v0.4.0 (2027-01-02)

### 自动模式局部 JPEG 补丁（ROI）
- 自动模式新增第三档：变化瓦片 >90 且 proto 2 设备时，若变化瓦片的 16px 对齐外接矩形面积 ≤ 内容区面积 60%，只编码/发送该矩形的 `fmt=1` JPEG 补丁（`ROI_MAX_AREA_RATIO=0.6`），只重绘变化区域；外接矩形过大则回退裁边/整屏 JPEG，首帧清屏/换源/通知补刷仍完整帧
- 收益：局部区域大小不变时大幅减少 SPI 写入像素与网络字节（实测 208×160 局部补丁 SPI 约 20ms，可跑满 15fps 上限；全屏 480×270 约 83ms）；全屏高变化视频仍走裁边整帧，不受影响
- 日志区分 `局部 JPEG` 与 `裁边 JPEG`；新增 ROI 回归测试；pytest 23 项通过
- 固件 `v0.3.5`；主机端 `0.4.0`

## v0.3.9 (2027-01-02)

### 发布准备与交接文档
- Web 控制台「重启设备」确认改用页面自定义模态弹窗（支持 Esc/遮罩关闭、焦点管理），移除浏览器原生 `confirm()`；pytest 增加标记回归
- 新增文档导航 [docs/README.md](docs/README.md)、贡献/交接指南 [CONTRIBUTING.md](CONTRIBUTING.md)、开发指南「交接速览」；补充编译/烧录/干净固件/串口诊断（`status`/`spitest`）、设备 `/ota` 注意事项、80MHz SPI 测试结论、发布检查清单
- 固件 `v0.3.5`；主机端 `0.3.9`；pytest 22 项通过

## 固件 v0.3.5 (2027-01-02)

### SPI 超频深度测试与诊断工具
- 80MHz SPI 深度测试（`-DSPI_WRITE_HZ=80000000`）：整屏 `pushImage` 写入从 94ms 降到 49ms、全屏 JPEG 绘制约 97ms→68ms，但串口 `spitest` 写满屏确定性图案后经 MISO 读回 GRAM：**153,600 像素中 153,583 不一致（99.989%）**，判定当前 ESP32/杜邦线/屏模组在 80MHz 下信号不可靠，**不启用**，固件默认恢复 40MHz（94–95ms，`bad=0`）。请求 60MHz 会被 ESP32 SPI 分频舍入回 40MHz（write_ms 不变）。
- 新增串口诊断：`spitest`（写读回 GRAM 校验，覆盖当前画面）、`status` 增加 `spi=...Hz`、`drawLast/Avg/Max/N`（JPEG 解码+绘制耗时）；新增 `SPI_WRITE_HZ` 编译期覆盖宏，换短排线/屏模组后可复测。
- 固件 `v0.3.5`（Flash 69.6% / RAM 20.3%，干净构建不含 WiFi 凭据）；主机端仍为 `0.3.8`；pytest 22 项通过。

## v0.3.8 (2027-01-02)

### 固件 v0.3.4：裁边 JPEG（协议 proto 2）+ 15 秒 WS 读超时
- **裁边 JPEG**：设备 `hello` 增加 `"proto":2,"rect":1`；0x03 二进制帧支持 `fmt=1`：`[0x03,1,seq(u16),x,y,w,h(u16×4)] + JPEG`，固件只解码/绘制有效内容矩形，跳过黑边（16:9 内容 480×270 相比 480×320 写入像素 -15.6%、JPEG 体积约再 -5–7%）。旧主机发 `fmt=0` 仍整屏绘制，向后兼容
- **连接稳定性**：`platformio.ini` 增加 `-DWEBSOCKETS_TCP_TIMEOUT=15000`，Links2004 客户端读帧超时从 5s 提到 15s，避免 2.4G 突发丢包/阻塞超过 5 秒时主动以 1002 断开重连；实测 10 秒级 TCP 卡顿后可恢复不断线
- 主机端：`fit_rect()` 计算等比缩放后的有效内容矩形；重连/换源/改方向/通知关闭后先发整帧 JPEG 清屏，再切裁边帧；新增协议回归测试
- 固件 `v0.3.4`（Flash 69.5% / RAM 20.3%，干净构建不含 WiFi 凭据）；主机端 `0.3.8`；pytest 22 项通过

## v0.3.7 (2027-01-02)

### 主机端视频编码优化与断线诊断
- JPEG 编码开启 `optimize=True`（最优 Huffman 表）：量化表与画质不变，同质量单帧体积约减小 12–18%（实测 480×320 演示帧 q55 11038→9716B、q45 9820→8462B、q35 8637→7270B），编码耗时不变，降低 WiFi 突发流量并给更高帧率留出余量
- 设备断开日志记录 WebSocket 关闭码与原因（`设备关闭连接 ... code=1002`），确认视频推流时的偶发断线由设备端发起 1002 后自动重连
- 固件无改动（仍为 `v0.3.3`）；主机端版本 `0.3.7`；pytest 21 项通过

## v0.3.6 (2027-01-02)

### 自动编码：运动期锁定整帧 JPEG，消除瓦片/JPEG 交替条带
- 修复自动模式播放视频时 JPEG 与局部瓦片增量交替发送：未变化瓦片停留在上一张 JPEG（压缩残影），变动瓦片按无损刷新，屏幕出现条带式闪动；v0.3.6 进入运动期（单帧变化 >90 块瓦片）后保持 `AUTO_JPEG_HOLD_S = 1.5s` 整帧 JPEG，期间只发整帧 JPEG（静止 1.5 秒后小改动才回到瓦片增量）；换源/重连/改方向后的首帧铺底 JPEG 不进入保持期，静态窗口仍可瓦片 1:1 增量刷新
- 强制 JPEG 模式静止时不空转（画面无变化不重复发送）
- 换源（`set_source`）重置设备瓦片基线，避免新旧画面局部相似时残留旧内容
- 设备断开日志补充 WebSocket 关闭码与原因（`设备关闭连接 ... code=...`），便于排查推流中的重连
- 设备无改动（固件仍为 `v0.3.3`）；主机端版本 `0.3.6`；pytest 21 项通过

## v0.3.5 (2027-01-02)

### 屏幕方向 / 等比缩放 / 控制台精简
- **等比缩放**：屏幕区域/窗口抓取按长边等比缩放到当前画布，短边居中黑边（16:9 1080p → 480×270 + 上下各 25px 黑边），不再拉伸变形
- **旋转与翻转**：支持 0°/90°/180°/270° 旋转（0/180 横屏 480×320，90/270 竖屏 320×480）和水平/垂直镜像；Web 控制台「设备与网络」新增方向控制，`POST /api/orientation`，主机 `deskcast.json` 与设备 NVS 双持久化；设备在线时通过 `POST /config` 即时下发，离线时下次 `hello_ack` 自动同步
- **协议适配**：瓦片网格随方向动态为 30×20 或 20×30（600 块不变），hello 返回当前 `w/h/rotation`；Aspect fit 在竖屏下直接适配 320×480；通知浮层按当前屏宽自适应
- **移除 Web OTA**：控制台不再提供固件上传面板，主机 `/api/ota` 接口移除（固件烧录走脚本/平台工具或设备 HTTP `/ota`）；保留设备重启、设备信息读取与 `/api/orientation`
- **残影修复**：通知浮层关闭后请求整屏刷新（原来只刷顶部 96px，浮层期间被跳过的 JPEG/瓦片会残留）；JPEG 编码优先保留质量（优先 ≤14KB、下限 35，不再为 10KB 把页面压到低质量）；`drawJpg` 解码失败自动请求整屏补发
- 固件 `v0.3.3`（Flash 69.5%、RAM 20.3%）；主机端版本 `0.3.5`；pytest 20 项通过

## v0.3.4 (2027-01-02)

### Web 控制台 / API 文档交互优化
- **窗口列表**：每 6 秒自动刷新只在列表内容变化时重建下拉，不再打断当前选择；新增窗口数量/错误状态提示，无窗口时禁用「投此窗口」
- **日志/通知/状态**：日志支持刷新与复制，滚动到历史位置时不再强制拉回底部；通知历史和设备状态 JSON 仅在变化时重绘；通知标题支持 Enter 发送、正文支持 Ctrl/Cmd+Enter
- **OTA**：支持拖拽 .bin 固件、非 .bin 立即提示并禁用按钮、上传进度条、上传中按钮禁用；设备连接/重启/刷新与投屏操作增加处理中状态
- **区域框选**：改为 Pointer Events，支持触屏/触控笔；单击不残留选框；新增「重置为 480×320」
- **轮询与移动端**：标签页隐藏时暂停轮询，切回立即刷新；API 文档表格在窄屏横向滚动、目录随滚动高亮、复制增加回退；窗口预览改为可堆叠布局
- 固件无改动（仍为 `v0.3.2`）；主机端版本 `0.3.4`；pytest 16 项通过

## v0.3.3 (2027-01-01)

### 应用图标
- 新增 `host/assets/deskcast.ico`（16–256 多尺寸）与 `deskcast.png`：Windows 单文件 exe 通过 PyInstaller `--icon` 嵌入应用图标；托盘图标优先使用该 PNG；Web 控制台与 API 文档页新增 favicon/apple-touch-icon
- 打包脚本 `build_linux.sh`/`build_windows.ps1` 与 CI 统一带上 `assets/`，Windows CI 带 `--icon assets/deskcast.ico`
- 固件无改动（仍为 `v0.3.2`）；主机端版本 `0.3.3`；pytest 15 项通过

## v0.3.2 (2027-01-01)

### 投屏流畅度
- **默认编码改为 auto（自动）**：每帧按变化瓦片数自动选路——≤90 块发瓦片（静态文字 1:1 清晰、小更新低流量）；>90 块（滚动网页/翻页/视频）自动改发整帧 JPEG，一帧覆盖整屏，解决慢速 TCP 下“从上到下逐行刷屏像幻灯片”的问题
- JPEG 默认质量 55（质量优先：优先 ≤10KB、质量下限 25、WS 单帧硬上限 14.8KB）
- Web 控制台编码下拉：自动（推荐）/ 瓦片（最清晰）/ 视频（JPEG）；选 auto/jpeg 自动提示 FPS 设为 30
- 固件 `v0.3.2`、主机 `0.3.2`；pytest 15 项通过

## v0.3.1 (2027-01-01)

### 投屏/画质优化
- **修复宽瓦片行距导致的错位/残影**：`stageBuf` 固定行跨度暂存（16 块宽）→ 结束时按实际宽度紧凑拷到 `runBuf` → 整块 `pushImage`
- **SPI 默认 40MHz**（整屏理论 ~92ms ≈ 10fps；长杜邦线不稳定时改回 27MHz）
- **JPEG 视频模式质量优先**：默认 q45；优先 ≤10KB；质量下限 25（不为了塞进单窗口继续降画质）；25 档仍 >10KB 但 ≤14.8KB 直接用；仅超过 14.8KB 单帧上限才继续降；`drawJpg` 外层批处理 SPI 事务
- **JPEG 开关联动**：勾选视频模式自动把 FPS 设为 30 并提示点「应用投屏」
- **文档**：`implementation.md §1.12` 新增投屏性能与压缩方案调研/对比/取舍（瓦片/JPEG/PNG/RLE/WebP/UDP/增大 TCP 窗口），README/开发指南同步；关键代码中文注释
- 固件 `v0.3.1`，主机端 `0.3.1`；pytest 15 项通过

## v0.3.0 (2027-01-01)

### 精简固件 + BOOT 配网（移除触摸）
- **归档触摸**：v0.2.3 的 XPT2046 驱动、4 点校准、屏上 WiFi/状态/NTP UI 整体保存在分支 `archive/touch-ui-v0.2.3`（tag `v0.2.3`）；v0.3.0 固件移除全部触摸代码、右上角「WiFi 设置」按钮及主机 `/api/device/calibrate` 与 Web 触摸校准入口
- **精简固件**：RAM 20.3% / Flash 69.4%；只保留 WiFi/BOOT 配网、瓦片+JPEG 渲染、通知浮层、设备 HTTP
- **BOOT 配网门户完善**：长按 BOOT 2.5s 开 `DeskCast-XXXX` 热点（先停 WS/断 STA）；响应式页面含 2.4G 扫描去重排序、手动 SSID、密码显示/隐藏、主机 IP/端口/设备名、连接进度与结果；成功页显示 IP 后保留热点 1.8s 再关闭
- **NVS 持久化策略**：新 WiFi/主机配置先暂存 RAM，STA 真正连接成功后才写入 NVS；失败（15s 超时）或取消保留旧密钥/旧配置；实测错误密码失败后旧配置仍可重连、干净固件（无 secrets.h）复位后凭 NVS 连接成功
- **设备 HTTP**：`GET /config` 新增 `ap` 热点名；`POST /config` 支持改设备名；新增 `POST /reboot`（先回包 400ms 后重启，修复重启接口超时）

### 投屏/屏幕优化
- **修复宽瓦片花屏/残影**：连续瓦片合并用固定行跨度 `stageBuf` 暂存、结束时按实际宽度紧凑拷贝再 `pushImage`（此前行距变化导致整屏错位/乱码）；SPI 保持 27MHz
- **JPEG 视频模式**：新增二进制帧 type=0x03（整帧 JPEG ≤14.8KB，主机自适应降质量），固件 `lcd.drawJpg` 解码；全屏高变化 30fps 基准实测 7–8fps（接近 SPI 整屏上限）
- 瓦片消息上限 16 块（约 8.2KB），主机 `pack_tiles` 行内连续打包；设备端合并宽 `pushImage`
- 抓屏缩放改 BICUBIC；WiFi 各路径强制关闭省电（`setSleep(false)` + `esp_wifi_set_ps(WIFI_PS_NONE)`）

### Windows 窗口修复
- 根因：Windows exe 未安装 `pywin32`，`win32gui=None` 时静默返回空列表；`requirements.txt` 增加 `pywin32>=306 ; sys_platform == "win32"`，缺失时明确报错，CI 构建前校验 `import win32gui`
- 窗口枚举过滤 `WS_EX_TOOLWINDOW`、UWP 挂起窗口（`DWMWA_CLOAKED`）、最小化/过小/系统窗口；窗口坐标用 DWM 扩展边框，启动设置 DPI 感知；窗口几何缓存 0.25s

### Web 控制台/API
- 「设备与网络」面板：设备信息（名称/固件/IP/回连主机/配网热点名）、刷新、重启、BOOT 配网步骤、配置路径
- 显示器截图每 2s 自动刷新；窗口下拉选中后在截图上高亮并显示每 2s 刷新的窗口实时预览（新接口 `GET /api/window/preview`）
- 操作反馈 toast：应用投屏、投此窗口、连接设备、重启、通知、OTA、刷新窗口/设备信息、切换编码均即时提示
- 新增 `POST /api/encoding`（tiles/jpeg）与视频模式开关、FPS 预设按钮；API 文档同步（移除触摸、加入设备信息/重启/编码/窗口预览）
- 关键代码补充中文注释；pytest 15 项通过

## v0.2.3 (2027-01-01)

### 新增
- **ESP32 屏上触摸 UI**
  - 投影/空闲状态页右上角常驻「WiFi 设置」按钮（96×32，覆盖 12 块瓦片并自动跳过，不被投影覆盖）
  - 状态菜单：WiFi SSID/RSSI、IP、主机地址与 WebSocket 状态、NTP 日期时间、固件/内存/触摸校准状态
  - WiFi 切换：异步扫描 2.4G 网络列表（去重、按信号排序、每页 6 个、刷新/翻页/手动输入 SSID）
  - 屏上密码键盘：5×10 按键（qwerty/数字/符号、Shift、123/ABC、显示/隐藏、空格、删除、确定）
  - 连接进度（已等待秒数、15 秒超时）与结果页（成功显示 IP/信号/时间/WS 状态，5 秒自动或点「完成」返回；失败可重试/换网络/关闭）
  - NTP 时间同步（UTC+8，`ntp.aliyun.com` / `cn.pool.ntp.org` / `pool.ntp.org`）；WS 断开时空闲页每秒刷新 IP/主机/时间
  - 串口调试命令 `time`、`tap <x> <y>`（模拟触摸）；固件版本 `v0.2.3`（Flash 71.9%，RAM 16.0%）
- **触摸响应与卡顿修复**
  - XPT2046 改为强制轮询（`pin_int=-1`）：T_IRQ 未接/接触不良时不再时好时坏；采样间隔 30ms → 15ms
  - 键盘按键改为局部刷新（敲键 5-15ms，Shift/123 ~49ms）；UI 绘制批量 SPI 事务；去掉圆角矩形
  - 右上角「WiFi 设置」命中区外扩（x 356-479 / y 0-51）
  - WiFi 列表改为扫描前断连 + 同步扫描（约 2.9s，本次 49 个原始 AP 去重为 24 个），完成后自动恢复已保存网络，修复连接状态下异步扫描失败/WS 掉线
- **主机端**：版本号 `0.2.3`（页面与 v0.2.2 功能一致）；API 文档/示例同步固件版本

### 测试
- 串口模拟触摸走通：打开状态菜单（redraw 271ms）→ 切换 WiFi → 同步扫描 24 个网络（2922ms）→ 自动恢复 WiFi/WS 重连 → 手动输入键盘（213ms）→ 敲键 5-15ms / Shift 49ms → 完整输入 SSID/密码连接成功 → 结果页 5s 自动返回投屏（全屏刷新 600 块）
- `time` 输出 NTP 同步时间 `2027-01-01 20:06:44`，`touch=1`
- `pytest` 12 项通过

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
