# DeskCast 文档导航

DeskCast：ESP32 + 3.5 寸 480×320 ILI9488 SPI TFT 的桌面窗口/区域投屏与通知副屏。主机端 Python（FastAPI + WebSocket + Web 控制台）抓屏并编码，设备固件解码绘制；支持 0°/90°/180°/270° 旋转、水平/垂直镜像、瓦片无损增量与整帧/裁边 JPEG。

## 文档索引

| 文档 | 类型 | 适合谁 | 内容 |
|:--|:--|:--|:--|
| [README](../README.md) | 入口 | 所有人 | 项目定位、功能、接线概要、安装与最小用法、文档索引 |
| [development.md](development.md) | how-to（怎么做） | 开发者 / 接手项目的人 | 交接速览、环境搭建、**编译与烧录**、配网调试、主机运行、加功能、测试、故障排查、发布流程 |
| [wiring.md](wiring.md) | reference（是什么） | 动手接线的人 | ESP32 与 ILI9488 引脚表、接线图、引脚占用、上电注意 |
| [requirements.md](requirements.md) | reference（是什么） | 产品 / 测试 / 评审 | 需求清单、协议字段、验收标准 |
| [implementation.md](implementation.md) | explanation（为什么） | 维护者 / 二次开发者 | 架构、数据流、状态机、编码策略、性能取舍、需求→代码对照、验证记录、限制与路线图 |
| [CHANGELOG](../CHANGELOG.md) | 变更记录 | 所有人 | 每个版本的变更、兼容性、固件/主机版本对应 |
| [CONTRIBUTING.md](../CONTRIBUTING.md) | 贡献指南 | 贡献者 / 接手维护的人 | 快速开始、开发约定、提交前自检、issue/PR 信息 |

## 快速命令

```bash
# 主机端测试（23 项）
cd host && .venv/bin/python -m pytest -q tests/test_deskcast.py

# 启动主机端（Web 控制台 http://127.0.0.1:8098/）
cd host && .venv/bin/python -m deskcast_host --no-tray --host 0.0.0.0 --port 8098

# 固件编译与 USB 串口烧录（PlatformIO，ESP32 30-pin / CP2102）
cd firmware/deskcast_device
pio run
pio run -t upload        # 默认 upload_port=/dev/ttyUSB0，115200 8N1

# 串口诊断（115200）
# status   → WiFi/IP/heap/WS/SPI 频率/JPEG 绘制耗时
# spitest  → 写满屏图案后 MISO 读回 GRAM 逐像素校验（会覆盖当前画面）
# portal   → 打开配网热点；reboot → 重启
```

固件烧录、配网、开发约定与发布检查以 [development.md](development.md) 为准。
