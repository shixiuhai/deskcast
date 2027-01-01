# 3.5" TFT ↔ ESP32 接线（2027-01-01 实测点亮）

状态：**已实测点亮**（2027-01-01）。之前“只有背光、没有画面”是跳线接错，按本表逐针重接后正常（不是驱动/供电问题）。
面板：`480x320 V1.0` 红板，14-pin SPI，板载 XPT2046 触摸；驱动按 ILI9488 使用（`firmware/deskcast_device` 当前为 ILI9488 invert=0）。

## 屏背面 14 针（丝印正着看，从左到右）

```
1 VCC | 2 GND | 3 CS | 4 RESET | 5 DC/RS | 6 SDI(MOSI) | 7 SCK | 8 LED | 9 SDO(MISO) | 10 T_CLK | 11 T_CS | 12 T_DIN | 13 T_DO | 14 T_IRQ
```

- 前 9 针接 ESP32；后 5 针（TOUCH，XPT2046）v1 先不接。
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

## 接线表（已验证）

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

触摸（XPT2046，板载 U2，支持单点电阻触摸；v0.2.0 固件尚未启用）：推荐用**独立 HSPI + 空闲脚**，不共用显示 SPI：

| 屏触摸引脚 | ESP32 丝印 | GPIO | 说明 |
|---|---|---|---|
| T_CLK | D25 | GPIO25 | HSPI SCLK（输出） |
| T_DIN | D26 | GPIO26 | HSPI MOSI（ESP32→XPT2046，输出） |
| T_DO | D34 | GPIO34 | HSPI MISO（XPT2046→ESP32；输入专用脚，可用） |
| T_CS | D33 | GPIO33 | 触摸片选（输出） |
| T_IRQ | D35 | GPIO35 | 可选；输入专用脚，不接则轮询（需模块上有上拉或外接 10k 到 3.3V） |

- 显示 SPI 用 VSPI（18/19/23，27MHz），触摸用 HSPI（25/26/33/34，1MHz 左右），互不干扰；显示引脚不动。
- 剩余空闲脚：GPIO13、14、21、22、27、36、39（足够以后接 I2S 功放/喇叭）。

## 核对要点（踩过的坑）

1. **RESET 接 TX2（GPIO17），DC/RS 接 RX2（GPIO16）**——这两根顺序最容易反。
2. **SDI(MOSI) 接 D23（左列最底脚）**，不是 D22。
3. **SDO(MISO) 一定要接 D19**（读屏 ID / 保留可读）。
4. 只亮背光不显示：先按本表逐针核对跳线（不是先怀疑驱动）；本例 3V3/5V 都试过没变化，重接后点亮。
5. 刷机前确认没有其他程序占用 `/dev/ttyUSB0`（`fuser -v /dev/ttyUSB0` 可查），有就先停掉。
6. 断电接线，检查 VCC-GND 不短路再插 USB。

## 诊断与实测数据

- `firmware/tft_bringup`：每 4 秒轮换 4 种配置（红 ILI9488 inv0 / 绿 ILI9488 inv1 / 蓝 ST7796 inv0 / 黄 ST7796 inv1），BOOT 键手动切换，用于确认面板型号/invert。
- `firmware/deskcast_device`：ILI9488 invert=0，SPI 27MHz；WiFi + WebSocket `ws://<主机IP>:8098/ws/device`，16×16 瓦片 RGB565 直写。
- 实测：480×320 全屏填充 ≈140ms @27MHz（≈7fps，与 ILI9488 18-bit 色理论值一致）。
- 读 ID 不可靠（`0xD3` → `FF FF FF FF`，`0x04` → `2A 40 33 00`），以实际显示配置为准。
