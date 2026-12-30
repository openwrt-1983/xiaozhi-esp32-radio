# Aitver ESP32-C3 0.42" OLED (aitver-c3-042-oled)

## 概述

Aitver 出品的迷你 ESP32-C3 开发板（约 20×25mm），板载 0.42 英寸 SSD1306
OLED 显示屏（72×40 像素，I2C 地址 0x3C）。

## 芯片与通用性

- 主控为 **ESP32-C3FH4 / ESP32-C3FN4**（QFN32 封装，集成 4MB SPI Flash），
  是 ESP32-C3 系列的标准型号。GPIO 行为、Strapping 引脚（GPIO2/8/9）、
  启动逻辑均与乐鑫官方数据手册的标准 ESP32-C3 完全一致，与所有标准
  ESP32-C3 设计**通用**（pin-compatible）。
- 400KB SRAM，无 PSRAM；Wi-Fi 4 + BLE 5.0，板载陶瓷天线。
- 板载资源：USB-C（供电/下载）、BOOT + RST 按键、接 GPIO8 的 LED、
  13 个可用 GPIO（GPIO0-10、20、21；GPIO11-17 接内部 Flash，
  GPIO18/19 被 USB 占用）。

## 外扩方案（本板型配置）

- 麦克风：INMP441（I2S 数字麦，6 脚）——SCK/WS/SD 接 I2S
- 功放：MAX98357A——与麦克风共享 BCLK/LRC，SD(DIN) 独立引脚
- 音频走 NoAudioCodecSimplex（无 codec 芯片直连方案）

## 引脚映射（假设值，实测前待确认）

| 信号        | GPIO  | 备注                          |
|-------------|-------|-------------------------------|
| OLED SDA    | GPIO2 | **待确认**（丝印 SDA/SCL 标签在 GPIO8/9，为默认功能标签，非实际接线） |
| OLED SCL    | GPIO3 | **待确认**                    |
| 功放 SD(DIN)| GPIO4 |                               |
| I2S BCLK    | GPIO5 | 麦/放共享                     |
| I2S WS/LRC  | GPIO6 | 麦/放共享                     |
| 麦克风 SD   | GPIO7 |                               |
| LED         | GPIO8 | 官方确认                      |
| BOOT 键     | GPIO9 | 通常                          |
| I2S MCLK    | GPIO10|                               |

空闲脚：GPIO0、GPIO1、GPIO21。右排还有 3V3/GND/5V 电源脚。

## 验证方法（已内置开机自动扫描）

固件已内置开机 I2C 扫描：启动时遍历所有可用 GPIO 组合（13 个脚两两
组合）查找地址 0x3C 的 SSD1306，找到即用该引脚初始化屏幕，串口
（USB-Serial-JTAG）日志打印实际引脚，例如：

    OLED found: SDA=GPIO2 SCL=GPIO3 (addr 0x3C)

扫描不到（屏幕未接/损坏）则 fallback 到 config.h 假设值并打警告日志。
确认实际引脚后，可把它写进 config.h 作为永久默认值。

## 构建（2026-12-28 起：自包含板级目录，与 s3-supermini 同构）

本目录按官方 ESP-IDF 工程根布局组织（与 `s3-supermini` 同构），是**板级唯一源**：
全部修改过的源码、项目级 `CMakeLists.txt`/`Kconfig.projbuild` 在 `main/`（板型专属文件在
`main/boards/aitver/myesp32/aitver-c3-042-oled/`），分区表在 `partitions/v2/`，另有
`wifi_config/`、本地组件 `components/`、`sdkconfig`、`dependencies.lock.c3`。`build.sh` 会把官方源码
复制到源码根 `.build/aitver-c3-042-oled/project/`，再把本板 `main/` 整棵同步到这份独立工程；不修改官方源码，
也不读写其他版型目录。`sdkconfig`、`dependencies.lock`、`managed_components/`、`build/`
全部按板隔离。可用 `XIAOZHI_OFFICIAL_DIR=/path/to/official` 指定官方源码目录。

```bash
cd /mnt/sdb1/esp32/ym/xiaozhi-esp32-radio/myesp32/aitver-c3-042-oled
./build.sh            # 增量编译 + 验证 + 输出到本目录 out/
./全量编译.sh          # 全量重编（等价 build.sh clean）
./build.sh flash /dev/ttyUSB0   # 编译后整片烧录
```

- target: esp32c3，4MB Flash，无 PSRAM，分区表 `partitions/v2/4m-aitver-c3-042-oled.csv`
  （factory 3.4844MB + assets 392K + LittleFS 72K）
- 唤醒词：ESP_WAKE_WORD / WakeNet9s（"你好小智"）；语言 zh-CN；控制台 USB-Serial/JTAG
- 内存约束：WiFi 缓冲收紧（STATIC_RX=2/DYNAMIC_RX=4/DYNAMIC_TX=16）、
  TLS 入站 16384（动态缓冲按需分配，匹配标准 16KB TLS record）、lwIP socket 14、`/radio/save` 与 `/library/save` body 上限 16KB
- 编译环境：便携 `env/`（ESP-IDF 6.1.1 + Python 3.12 + CMake 3.28.3），随移动硬盘迁移
- 托管组件：默认组件备份在 `myesp32/组件备份/aitver-c3-042-oled/`（与 `esp32_wroom_32u/` 按板型隔离），
  以 `dependencies.lock.c3` 的 `component_hash` 为唯一权威。离线构建从备份恢复；备份缺失或哈希不符时
  联网下载、按锁校正并自动回填备份，同时清理工程与备份中的多余残留（自愈，无需人工干预）
- 输出：5 个产物写入本目录 `out/4MB/`，文件名带板型代号和烧录地址：`xiaozhi-esp32-c3-{bootloader-0x0,partition-table-0x8000,app-0x10000,generated-assets-0x38c000,full-0x0}.bin`；全量包已用 0xFF 补齐整片 4MB，另分发到 `/mnt/sdb1/esp32/666` 和 `/mnt/sdc1/xz/xiaozhi-esp32-radio`（目录不可用时告警跳过）。LFS 由固件挂载时初始化，不单独输出 bin。

## 引脚与显示（以 config.h 为准）

上方「引脚映射（假设值）」与「开机 I2C 扫描」为早期记录，**已过时**。
现行权威配置见 `config.h`：OLED SDA=GPIO5 / SCL=GPIO6，LED=GPIO8，BOOT=GPIO9；
I2S（C3 单 I2S 控制器，麦/放共享 BCLK/WS，16k/16k `NoAudioCodecDuplex`）：

| 信号 | GPIO | 说明 |
|------|------|------|
| BCLK / SCK（共享） | GPIO1 | MAX98357A BCLK + INMP441 SCK |
| LRC / WS（共享） | GPIO0 | MAX98357A LRC + INMP441 WS |
| MAX98357A DIN（SPK DOUT） | GPIO2 | strapping 脚，作输出，上电保持高 |
| INMP441 SD（MIC DIN） | GPIO3 | 麦克风数据 |
| OLED SDA / SCL | GPIO5 / GPIO6 | 板载 0.42" SSD1306 |
| LED / BOOT | GPIO8 / GPIO9 | 板载 |

空闲脚：GPIO4、GPIO7、GPIO10、GPIO20、GPIO21（GPIO2/8/9 为 strapping）。
72×40 SSD1306 带列偏移 28 与镜像，开机无 I2C 扫描。

> 完整接线（逐脚表、供电、strapping 注意事项、变更历史）见同目录 `接线说明.md`，
> 配套示意图见 `work/aitver-c3-042-oled-wiring.svg`。

> AI生成
