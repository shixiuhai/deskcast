# 3.5" TFT ↔ ESP32 接线（显示 + 触摸，完整版）

状态：**显示已实测点亮**（2027-01-01）；**触摸已接线、4 点校准与 NVS 保存已实测**（v0.2.1 起）；v0.2.3 起屏上提供常驻「WiFi 设置」按钮、状态菜单与 WiFi 扫描/键盘。
面板：`480x320 V1.0` 红板，14-pin SPI，驱动 IC **ILI9488**（invert=0，SPI 27MHz），板载 **XPT2046** 电阻触摸。
固件引脚定义见 `firmware/deskcast_device/src/main.cpp` 顶部 `PIN_*` 常量；开发板为 ESP32 30-pin DOIT DevKit V1（USB 口为 CP2102）。

## 屏背面 14 针（丝印正着看，从左到右）

```
1 VCC | 2 GND | 3 CS | 4 RESET | 5 DC/RS | 6 SDI(MOSI) | 7 SCK | 8 LED | 9 SDO(MISO) | 10 T_CLK | 11 T_CS | 12 T_DIN | 13 T_DO | 14 T_IRQ
```

- 前 9 针是显示（v0.2.0 起接入）；后 5 针是触摸（XPT2046，v0.2.1 起接入，见下文触摸接线）。
- 板上 U2 = 16 脚触摸 IC（XPT2046 兼容）；Q1 = 背光三极管（LED 脚是控制端，可 PWM 调光）；U1 为小板载稳压/器件。
- VCC 可接 3V3 或 VIN(5V)；逻辑 3.3V，数据脚绝不能接 5V。

## ESP32 30-pin 实体位置（USB 口朝上）

| 从上往下 | 左列丝印 | 右列丝印 |
|---|---|---|
| 1 | **3V3** | **VIN**（5V） |
| 2 | **GND** | GND |
| 3 | D15 | D13 |
| 4 | D2 | D12 |
| 5 | **D4** | D14 |
| 6 | **RX2** | D27 |
| 7 | **TX2** | D26 |
| 8 | D5 | D25 |
| 9 | **D18** | D33 |
| 10 | **D19** | **D32** |
| 11 | D21 | D35 |
| 12 | RX0 | D34 |
| 13 | TX0 | VN |
| 14 | D22 | VP |
| 15 | **D23** | EN |

## 完整接线总表（显示 9 针 + 触摸 5 针，共 14 针）

| 屏引脚（丝印） | 功能 | ESP32 丝印 | 物理位置（USB 朝上） | GPIO | 方向/说明 |
|---|---|---|---|---|---|
| 1 VCC | 电源 | **3V3** 或 **VIN**(5V) | 左列 1 / 右列 1 | — | 3.3V/5V 均可（板载 U1 稳压） |
| 2 GND | 地 | **GND** | 左列 2 / 右列 2 | — | 必须共地 |
| 3 CS | 显示片选 | **D4** | 左列 5 | GPIO4 | ESP32 输出 |
| 4 RESET | 显示复位 | **TX2** | 左列 7 | GPIO17 | ESP32 输出（不是硬件 UART 用途） |
| 5 DC/RS | 数据/命令选择 | **RX2** | 左列 6 | GPIO16 | ESP32 输出（接反会白屏/花屏） |
| 6 SDI(MOSI) | 显示 SPI 数据入 | **D23** | 左列 15（最下面） | GPIO23 | VSPI MOSI，ESP32 输出 |
| 7 SCK | 显示 SPI 时钟 | **D18** | 左列 9 | GPIO18 | VSPI SCLK，ESP32 输出 |
| 8 LED | 背光控制 | **D32** | 右列 10 | GPIO32 | 经板上 Q1 三极管，ESP32 输出（当前常亮，可 PWM） |
| 9 SDO(MISO) | 显示 SPI 数据出 | **D19** | 左列 10 | GPIO19 | VSPI MISO，输入（读屏 ID/保留） |
| 10 T_CLK | 触摸 SPI 时钟 | **D25** | 右列 8（第 8 行右） | GPIO25 | HSPI SCLK，ESP32 输出 |
| 11 T_CS | 触摸片选 | **D33** | 右列 9 | GPIO33 | ESP32 输出 |
| 12 T_DIN | 触摸 SPI 数据入 | **D26** | 右列 7（第 7 行右） | GPIO26 | HSPI MOSI（ESP32→XPT2046），**不是接 D34** |
| 13 T_DO | 触摸 SPI 数据出 | **D34** | 右列 12 | GPIO34 | HSPI MISO（XPT2046→ESP32），输入专用脚 |
| 14 T_IRQ | 触摸中断（可选） | **D35** | 右列 11 | GPIO35 | 输入专用脚，可不接；固件为纯轮询不使用该脚（`pin_int=-1`） |

## 接线表（显示 9 针，已验证）

| 屏引脚 | 接 ESP32 丝印 | 位置 | GPIO |
|---|---|---|---|
| VCC | 3V3 或 VIN（5V） | 左列 1 / 右列 1 | — |
| GND | GND | 左列 2 / 右列 2 | — |
| CS | **D4** | 左列 5 | GPIO4 |
| RESET | **TX2** | 左列 7 | GPIO17 |
| DC/RS | **RX2** | 左列 6 | GPIO16 |
| SDI(MOSI) | **D23** | 左列 15（最下面） | GPIO23 |
| SCK | **D18** | 左列 9 | GPIO18 |
| LED | **D32** | 右列 10 | GPIO32 |
| SDO(MISO) | **D19** | 左列 10 | GPIO19 |

触摸（XPT2046，板载 U2，支持单点电阻触摸；**v0.2.1 固件已启用**）：使用**独立 HSPI + 空闲脚**，不共用显示 SPI：

| 屏触摸引脚 | ESP32 丝印 | GPIO | 说明 |
|---|---|---|---|
| T_CLK | D25 | GPIO25 | HSPI SCLK（输出） |
| T_DIN | D26 | GPIO26 | HSPI MOSI（ESP32→XPT2046，输出） |
| T_DO | D34 | GPIO34 | HSPI MISO（XPT2046→ESP32；输入专用脚，可用） |
| T_CS | D33 | GPIO33 | 触摸片选（输出） |
| T_IRQ | D35 | GPIO35 | 可选；输入专用脚，不接则轮询（需模块上有上拉或外接 10k 到 3.3V） |

- 显示 SPI 用 VSPI（18/19/23，27MHz），触摸用 HSPI（25/26/33/34，1MHz 左右），两套总线互不干扰；显示引脚不动。
- T_IRQ 可不接：固件把驱动设为纯轮询（`cfg.pin_int = -1`，每 15ms 调用 `getTouch()`），不看 T_IRQ 电平；接了也不影响。
- 触摸的 T_DIN / T_DO 方向最容易接反：T_DIN 接 ESP32 的输出脚 D26，T_DO 接 ESP32 的输入脚 D34。
- 屏上 VCC/GND 先接 3V3 或 VIN 都可以；逻辑电平是 3.3V，SDI/SCK/CS/DC/RESET 等数据脚不要接 5V。

## 引脚占用总览（ESP32 30-pin 全部接口）

| 用途 | 引脚 |
|---|---|
| 显示 SPI（VSPI，27MHz） | SCK=GPIO18、MOSI=GPIO23、MISO=GPIO19、CS=GPIO4 |
| 显示控制 | DC/RS=GPIO16（RX2 丝印）、RESET=GPIO17（TX2 丝印）、背光 LED=GPIO32 |
| 触摸 SPI（HSPI，1MHz） | SCLK=GPIO25、MOSI=GPIO26、MISO=GPIO34、CS=GPIO33；IRQ=GPIO35 可接可不接（固件纯轮询不使用） |
| 按键 | BOOT=GPIO0（短按关通知/长按 2.5s 配网）、EN=复位（硬件） |
| 串口 USB | GPIO1(TX0)/GPIO3(RX0) 经 CP2102 接 USB，固件日志 115200 |
| 未使用（可扩展） | GPIO13、GPIO14、GPIO21、GPIO22、GPIO27、GPIO36、GPIO39（I2S 功放/喇叭等） |

> 注意：GPIO16/17 在 ESP32 上虽标为 RX2/TX2，这里当普通 GPIO 做显示 DC/RESET，没有接 UART2；串口日志走 USB（CP2102）。

## 触摸校准与使用（v0.2.1）

1. 刷入 v0.2.1 固件并连上主机端。
2. 触发校准（三选一）：
   - 屏幕右上角「WiFi 设置」→ 状态菜单「触摸校准」；
   - Web 控制台点「触摸校准」，主机下发 `{"type":"cmd","name":"touch_cal"}`；
   - 串口发一行 `cal`。
3. 屏幕清屏并提示“触摸校准：依次点四个角点”；用笔尖或指甲依次点四个标记点，点完自动保存。
4. 校准参数（8 个 `uint16`）写入 NVS 的 `deskcast/tcal`，串口打印 `[TOUCH] calibration saved: ...`；重启后打印 `[TOUCH] calibration loaded from NVS` 并自动生效，重新烧录 app/OTA 不会丢（`erase_flash` 会清掉，需要重新校准）。
5. 校准后点击屏幕会打印 `[TOUCH] tap x=... y=...`；交互包括：点按关闭通知浮层（`notify_ack` + `refresh_rect(0,0,480,96)`）、点右上角「WiFi 设置」打开状态/WiFi 菜单、点「触摸校准」重新校准。
6. 如果四个点没有点完（例如中途断电/复位），旧校准保持不变；校准提示期间 WebSocket 可能短暂无响应，属正常（`loop` 阻塞在 4 点采样），点完自动恢复。

排查：

- 完全没有 `[TOUCH] tap`：检查 T_CLK/T_DIN/T_DO/T_CS 四根线（D25/D26/D34/D33）是否接反（T_DIN 是 ESP32→屏，T_DO 是屏→ESP32，容易接反）；确认 `lcd.getTouch()` 能读到值。
- 坐标偏移/方向反：重新做一次 4 点校准。
- 日志 `not calibrated yet`：还没校准或 NVS 被清空，重新触发校准。

## 核对要点（踩过的坑）

1. **RESET 接 TX2（GPIO17），DC/RS 接 RX2（GPIO16）**——这两根顺序最容易反。
2. **SDI(MOSI) 接 D23（左列最底脚）**，不是 D22。
3. **SDO(MISO) 一定要接 D19**（读屏 ID / 保留可读）。
4. 只亮背光不显示：先按本表逐针核对跳线（不是先怀疑驱动）；本例 3V3/5V 都试过没变化，重接后点亮。
5. 刷机前确认没有其他程序占用 `/dev/ttyUSB0`（`fuser -v /dev/ttyUSB0` 可查），有就先停掉。
6. 断电接线，检查 VCC-GND 不短路再插 USB。

## 诊断与实测数据

- `firmware/tft_bringup`：每 4 秒轮换 4 种配置（红 ILI9488 inv0 / 绿 ILI9488 inv1 / 蓝 ST7796 inv0 / 黄 ST7796 inv1），BOOT 键手动切换，用于确认面板型号/invert。
- `firmware/deskcast_device`：ILI9488 invert=0，SPI 27MHz；WiFi + WebSocket `ws://<主机IP>:8098/ws/device`，16×16 瓦片 RGB565 直写；v0.2.1 起 XPT2046 走独立 HSPI（D25/D26/D34/D33），4 点校准参数存 NVS，支持点击关通知；v0.2.2 接线不变。
- 实测：480×320 全屏填充 ≈140ms @27MHz（≈7fps，与 ILI9488 18-bit 色理论值一致）。
- 读 ID 不可靠（`0xD3` → `FF FF FF FF`，`0x04` → `2A 40 33 00`），以实际显示配置为准。
