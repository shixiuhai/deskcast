# 3.5" TFT ↔ ESP32 接线（显示 + 触摸，完整版）

状态：**显示已实测点亮**（2027-01-01）。**触摸驱动/校准/屏上 UI 已归档**到分支 `archive/touch-ui-v0.2.3`（tag `v0.2.3`），当前 v0.3.0 精简固件**不使用触摸引脚**，配网改为长按 BOOT 2.5s 开启热点网页；以下触摸接线保留供以后重新启用参考。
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

触摸（XPT2046，板载 U2，单点电阻触摸；**v0.3.0 固件不启用，代码已归档**）：硬件上走独立 HSPI + 空闲脚，不共用显示 SPI：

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
| 触摸 SPI（HSPI，旧 v0.2.1-v0.2.3 用；v0.3.0 固件不启用） | SCLK=GPIO25、MOSI=GPIO26、MISO=GPIO34、CS=GPIO33、IRQ=GPIO35（可选） |
| 按键 | BOOT=GPIO0（短按关通知/长按 2.5s 配网）、EN=复位（硬件） |
| 串口 USB | GPIO1(TX0)/GPIO3(RX0) 经 CP2102 接 USB，固件日志 115200 |
| 未使用（可扩展） | GPIO13、GPIO14、GPIO21、GPIO22、GPIO25、GPIO26、GPIO27、GPIO33、GPIO34、GPIO35、GPIO36、GPIO39（v0.3.0 触摸脚也空闲） |

> 注意：GPIO16/17 在 ESP32 上虽标为 RX2/TX2，这里当普通 GPIO 做显示 DC/RESET，没有接 UART2；串口日志走 USB（CP2102）。

## 触摸（归档说明）

v0.2.1-v0.2.3 曾启用触摸：XPT2046 走独立 HSPI（D25/D26/D34/D33），4 点校准参数存 NVS `deskcast/tcal`，v0.2.3 增加屏上状态菜单/WiFi 列表/键盘/NTP。由于触摸操作卡顿、体验不佳，相关代码整体归档到 Git 分支 **`archive/touch-ui-v0.2.3`**；v0.3.0 精简固件移除了 `Touch_XPT2046`、校准、屏上 UI 和右上角 WiFi 按钮，只需要接显示 9 针。当前配网使用长按 BOOT 2.5s 的网页门户，详见 README「ESP32 配网」。

## 核对要点（踩过的坑）

1. **RESET 接 TX2（GPIO17），DC/RS 接 RX2（GPIO16）**——这两根顺序最容易反。
2. **SDI(MOSI) 接 D23（左列最底脚）**，不是 D22。
3. **SDO(MISO) 一定要接 D19**（读屏 ID / 保留可读）。
4. 只亮背光不显示：先按本表逐针核对跳线（不是先怀疑驱动）；本例 3V3/5V 都试过没变化，重接后点亮。
5. 刷机前确认没有其他程序占用 `/dev/ttyUSB0`（`fuser -v /dev/ttyUSB0` 可查），有就先停掉。
6. 断电接线，检查 VCC-GND 不短路再插 USB。

## 诊断与实测数据

- `firmware/tft_bringup`：每 4 秒轮换 4 种配置（红 ILI9488 inv0 / 绿 ILI9488 inv1 / 蓝 ST7796 inv0 / 黄 ST7796 inv1），BOOT 键手动切换，用于确认面板型号/invert。
- `firmware/deskcast_device`（v0.3.0）：ILI9488 invert=0，SPI 27MHz；WiFi + WebSocket `ws://<主机IP>:8098/ws/device`；16×16 瓦片 RGB565 行合并直写 + JPEG 整帧（drawJpg）；触摸代码已归档，不使用触摸引脚。
- 实测：480×320 全屏填充 ≈140ms @27MHz（≈7fps，与 ILI9488 18-bit 色理论值一致）。
- 读 ID 不可靠（`0xD3` → `FF FF FF FF`，`0x04` → `2A 40 33 00`），以实际显示配置为准。
