# esp32_wroom_32u

ESP32-WROOM-32U 开发板板级目录，按 `myesp32/aitver-c3-042-oled/`（同无 PSRAM）照搬适配。
目录及新建文件统一使用小写命名。

## 图片确认

- 模块丝印：`ESP32-WROOM-32U`。
- 开发板可见：板载天线座（U.FL/IPEX，模块无 PCB 天线）、Micro-USB 接口、EN 与 BOOT 按键、PWR 指示灯及两侧 30 针排针（标准 ESP32 DevKit V1 引脚）。
- 三张用户照片归档在 `myesp32/参考资料/esp32_wroom_32u/`（图片来源目录）。

## 硬件与接线（默认配置，以 `config.h` 为准）

模块为 classic ESP32（Xtensa LX6 双核 240MHz，520KB SRAM，无 PSRAM，默认按 4MB Flash；
请用 `esptool flash_id` 实测确认 Flash 容量）。**U 后缀模块没有板载 PCB 天线，必须外接 U.FL 天线再上电。**

外设套用 C3 板方案：INMP441 数字麦 + MAX98357A 功放（共享 BCLK/WS）+ **0.91" SSD1306 OLED（128×32，I2C 地址 0x3C）**，
沿用小智语音助手 + 网络收音机固件（配网页、电台模块、OLED 防烧屏等全部保留）。

| 信号 | GPIO | 备注 |
|------|------|------|
| OLED SDA | GPIO13 | I2C0，0.91" 128×32 SSD1306 |
| OLED SCL | GPIO14 | I2C0（避开 GPIO12 strapping 脚） |
| I2S BCLK / SCK（共享） | GPIO26 | MAX98357A BCLK + INMP441 SCK |
| I2S LRC / WS（共享） | GPIO25 | MAX98357A LRC + INMP441 WS |
| MAX98357A DIN（SPK DOUT） | GPIO27 | |
| INMP441 SD（MIC DIN） | GPIO34 | 仅输入脚 |
| 板载 LED | GPIO2 | D2 蓝光 LED，**低电平点亮**（实测，同 C3 极性；`single_led.cc` output_invert=1） |
| BOOT 键 | GPIO0 | 低电平有效 |

保留脚说明：GPIO6~11 接内部 Flash、GPIO1/3 为 UART0 控制台、GPIO0/2/12/15 为 strapping 脚，均未占用。
注意：GPIO12（MTDI）是 strapping 脚，上电高电平会把 flash 电压切成 1.8V，导致 `boot:0x33` / `flash read err, 1000`
无限重启；OLED 模块 SCL 线上的上拉电阻正好会拉高它，因此 SCL 改用安全的 GPIO14，SDA 保持 GPIO13。
屏幕已按 0.91" 128×32 配置（`DISPLAY_WIDTH 128` / `DISPLAY_HEIGHT 32` /
`DISPLAY_COLUMN_OFFSET 0` / 镜像 false,false），走 IDF 通用 SSD1306 初始化与 `SetupUI_128x32()` 布局。
若改用 0.96" 128×64，只需把 `DISPLAY_HEIGHT` 改为 64；若显示上下/左右颠倒，用配网页「180° 反转」开关或改镜像宏。

## 与 C3 板的关键差异

- target `esp32`（Xtensa，UART0 控制台），不是 `esp32c3`（RISC-V，USB-Serial/JTAG）。
- **离线唤醒词不可用**：官方 Kconfig 规定 `USE_ESP_WAKE_WORD` 仅支持 C3/C5/C6 或 (ESP32 + PSRAM)；
  本板固定 `CONFIG_WAKE_WORD_DISABLED=y`，通过 BOOT 键触发对话。配网页提供「蓝牙」页签可启用经典蓝牙音频
  （默认关闭模式 0，不初始化协议栈、不占用无 PSRAM 的内部堆）。
- **无 PSRAM 低内存电台路径**：`radio_player.cc` 原先把明文 HTTP 降级、PCM 抖动缓冲、低内存插值重采样
  限定在 `CONFIG_IDF_TARGET_ESP32C3`；本板同为无 PSRAM（堆总量约 331 KiB），已放开为 C3 + classic ESP32
  共用，避免经典 ESP32 退回无抖动缓冲的同步直写路径。
- **CPU 频率 240 MHz**：sdkconfig 不能再沿用 C3 模板的 160 MHz（`CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`），
  配网页状态栏显示的 CPU 频率取该编译期配置，现为 240 MHz。
- 板载 LED 同样低电平点亮（阳极经电阻接 3V3，阴极接 GPIO2；按高电平配会常亮不闪，已改正）；接线/GPIO 全量重映射到 30 针 DevKit V1 可用脚。
- **内部堆统计口径**：classic ESP32 的 IRAM 堆（本固件 `0x4008FAD0~0x400A0000` 约 65 KiB，仅 32 位访问、
  无 `MALLOC_CAP_8BIT`）也属于内部 RAM 堆。配网页 `/status` 的「内部堆内存 已用/空闲」与串口 `Diag heap=`、
  `free sram` 统一用 `MALLOC_CAP_INTERNAL` 统计（含 IRAM 堆），不再用 `INTERNAL|8BIT`（那样只算 DRAM/DIRAM
  约 266 KiB）。本固件堆总量约 **331 KiB**（266 DRAM + 65 IRAM）；芯片 520KB SRAM 的其余部分是
  双核 I-cache 64KB、IRAM 代码约 63KB、静态 data/bss 约 58KB、ROM 保留约 4KB，本就不属于堆。
  另：`0x40070000~0x40080000` 的 64KB 是 PRO/APP 指令缓存，不是堆。

## 构建（独立工程，与其他板型隔离）

板级目录是自包含唯一源：`main/`（含板型专属 `main/boards/aitver/myesp32/esp32_wroom_32u/`）、
`wifi_config/`、`components/`、`partitions/`、`sdkconfig`、`dependencies.lock.esp32`。
`build.sh` 会把官方源码复制到 `$OFFICIAL_DIR/.build/esp32_wroom_32u/project/`，再同步本板 `main/`，
不改官方源码、不读写其他板型目录。可用 `XIAOZHI_OFFICIAL_DIR` 指定官方源码目录。

> **离线组件备份（与 `s3-supermini` / C3 同机制）**：统一放在 `myesp32/组件备份/esp32_wroom_32u/`，
> 按版型隔离，以板级 `dependencies.lock.esp32` 为唯一权威、按 `.component_hash` 校验。
> 备份里有且 hash 与锁一致就复制到工程 `managed_components/`；缺或不符则联网下载并按锁校正、
> 成功后自动回填备份，同时清理工程与备份里白名单外的残留组件。全量编译不清空该备份目录，
> 因此离线可直接使用，无需每次联网。

```bash
cd /mnt/sdb1/esp32/ym/xiaozhi-esp32-radio/myesp32/esp32_wroom_32u
./build.sh                      # 增量编译 + 验证 + 输出 + 分发
./build_full.sh                 # 全量重编（等价 build.sh clean）
./build.sh flash /dev/ttyUSB0   # 编译后整片烧录 0x0
```

- target: esp32，4MB Flash，无 PSRAM，分区表 `partitions/v2/4m-esp32-wroom-32u.csv`
  （factory 3.4844MB + assets 392K + lfs 72K）
- 产物输出到本板 `out/4MB/`，文件名带 `wroom32u` 代号和烧录地址；全量包另分发到
  `/mnt/sdb1/esp32/666` 和 `/mnt/sdc1/xz/xiaozhi-esp32-radio`（目录不可用时告警跳过）。
- 首次独立工程缺少托管组件时会联网下载并回填到 `myesp32/组件备份/esp32_wroom_32u/`；之后走离线策略。

## 蓝牙音频（经典蓝牙 BR/EDR，A2DP）

本板使用 classic ESP32 自带的经典蓝牙（`sdkconfig` 已开 `CONFIG_BT_ENABLED=y`、
`CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY=y`、`CONFIG_BT_BLUEDROID_ENABLED=y`、
`CONFIG_BT_CLASSIC_ENABLED=y`、`CONFIG_BT_A2DP_ENABLE=y`、`CONFIG_BT_BLE_ENABLED=n`），
由板级 `main/boards/aitver/myesp32/esp32_wroom_32u/bt_audio_manager.cc` 管理，
配网页在「WiFi」与「调试」之间新增「蓝牙」页签（接口 `/bt/status`、`/bt/devices`、
`/bt/mode`、`/bt/scan`、`/bt/scan_stop`、`/bt/connect`、`/bt/disconnect`、`/bt/remove`）。

- 角色（`mode` 存 NVS `bt/mode`，默认 0 关闭；切换角色会保存并重启设备，约数秒后生效）：
  - `0` 关闭：不初始化蓝牙协议栈、不建蓝牙任务，并在启动时调用 `esp_bt_mem_release(ESP_BT_MODE_BTDM)`
    把蓝牙控制器/协议栈静态预留内存（`CONFIG_BTDM_RESERVE_DRAM` 约 56 KB 及 host BSS）归还内部堆；
    否则 Wi-Fi 初始化会因内部 DRAM 不足报 `ESP_ERR_NO_MEM`。该释放不可逆（仅本次上电），
    因此开启蓝牙需经网页保存模式后重启。
  - `2` 蓝牙音箱（A2DP Sink）：手机/电脑搜索本机蓝牙名（`Xiaozhi-BT-XXXX`，后 4 位为 MAC 末两字节）
    连接，SBC 解码后的 PCM 重采样到 16 kHz 单声道经 `AudioCodec::OutputData` 送 MAX98357A，
    播放期间屏蔽本机其它提示音/输出。
  - `1` 蓝牙发射（A2DP Source）：纯蓝牙模式下没有音源（小智不运行），配网页已禁用该选项，暂不可用。
- **纯蓝牙模式**：实测 classic 蓝牙启动后内部堆仅剩约 40 KB，LVGL 应用主题时 `malloc` 失败进入
  `LV_ASSERT_NULL` 的 `while(1)` → 看门狗（classic 蓝牙常驻约 90 KB，而 mode 0 下 WiFi+云端+LVGL
  跑完也只剩 70~80 KB，无法共存）。因此 `bt/mode` 为 1/2 时 `main/main.cc` 不初始化 `Application`
  （不连 WiFi、不跑小智云端/Opus/MCP/OTA），只初始化板级（OLED、音频 codec、BtAudio）并进入
  `BtAudioRunStandalone()`：OLED 状态栏显示角色（`BT Sink`），下一行轮播本机蓝牙名 / `Pair & connect` /
  `Hold BOOT 3s`，连接后显示对端名（非 ASCII 名回退 MAC）。配网页在纯蓝牙模式下不可访问（无 WiFi）。
- 退出纯蓝牙模式：**长按板上 BOOT 键 3 秒**，把 `bt/mode` 写回 0 并重启，回到小智 WiFi 模式。
- 配对：SSP Just Works（IO Capability None），旧设备 PIN 请求自动回 `0000`；已配对列表可取消配对。
- 内存：协议栈仅在 `mode` 为 1/2 的那次上电初始化并常驻（两个 4 KB 任务 + 两个 4 KB 环形缓冲 + 控制器/Bluedroid）；
  蓝牙模式不启动 WiFi/云端，内部堆余量约 40 KB（板级+LVGL+蓝牙）。
- 配网页「蓝牙」页每 2 秒串行轮询状态与设备列表（仅 mode 0，即小智 WiFi 模式下可访问）。

## 当前状态

板级文件按 classic ESP32（ESP32-WROOM-32U）适配，屏幕为 0.91" 128×32 SSD1306（I2C0 SDA=13/SCL=14），
音频为 INMP441 + MAX98357A（I2S0 duplex），LED 在 GPIO2；sdkconfig 已按 ESP32 240 MHz、4MB Flash、
经典蓝牙 A2DP 配置。已编译烧录并实测配网/显示/音频路径、蓝牙默认关闭时内存释放；蓝牙音箱模式已改为
纯蓝牙模式（不连 WiFi/云端），待实测蓝牙连接与播放；LED 亮度待按网页实测继续确认。

> AI生成
