# s3_supermini

ESP32-S3 SuperMini 板级目录。目录及后续新建文件统一使用小写命名。

## 硬件配置（已确认）

- 主控：ESP32-S3-WROOM-1-N4R2（4MB Flash + 2MB PSRAM，Xtensa LX7 双核 240MHz）
- 屏幕：0.96" OLED（128×64，I2C，SSD1306/SSD1315），带 4 按键
- 音频：ES8311 + NS4150B Codec 音频模块
- 板载：BOOT 键（GPIO0）、RGB LED（GPIO46，当前未启用）

## 接线

**以 `docs/wiring.md` 为唯一权威接线表**（2026-12-27 最终确认）：

| GPIO | 信号 | 用途 |
|---|---|---|
| 1 | SCL | I2C 时钟（OLED 与音频模块共用） |
| 2 | SDA | I2C 数据（OLED 与音频模块共用） |
| 4 / 5 / 6 / 7 | KEY1~4 | 4 个按键（播放暂停 / 切模式 / 停止电台 / 语音对话） |
| 8 | MCLK | I2S 主时钟（ES8311 需要） |
| 9 | SCLK | I2S 位时钟（mic 与 amp 共用） |
| 10 | DOUT | I2S 数据输出（→ 功放） |
| 11 | LRCK | I2S 声道时钟（mic 与 amp 共用） |
| 12 | DIN | I2S 数据输入（← 麦克风） |

接线原则：I2C 共用同一组 GPIO1/GPIO2；I2S 时钟 SCLK(9)/LRCK(11) 共用、单控制器全双工；按键直连 GPIO4~7。

## 自包含机制（官方源码更新覆盖后仍可编译）

本目录是自包含的板级源码包：保存了所有自研/修改过的文件副本。把本目录放到官方源码树下，或设置 `XIAOZHI_OFFICIAL_DIR=/path/to/official` 后运行 `./build.sh`，脚本会在源码根创建本板独立的 `.build/s3-supermini/project/` 并编译，不修改官方源码，也不读写其他版型。

> **修改规则（铁律）**：改代码一律优先改本目录下的对应副本（源）；编译缓存统一写入源码根 `.build/s3-supermini/`（板级目录不产生 `.build`），`sdkconfig`、`dependencies.lock`、`build/` 和固件输出均按板隔离；离线组件备份放在 `../组件备份/<板型>/`，按版型隔离、全量编译不清空；以板级 `dependencies.lock.*` 为唯一权威，按 `.component_hash` 校验，联网下载成功后自动回填，并清理白名单外残留（与 `esp32_wroom_32u` 同机制）。

板级目录按官方源码根目录布局分层组织，根目录只留 `build.sh`、`全量编译.sh` 和官方标准目录：

```
s3-supermini/
├── build.sh / 全量编译.sh     构建入口
├── main/                     对应官方 main/（顶层 *.cc/*.h、CMakeLists.txt、Kconfig.projbuild
│   │                         及 audio/ boards/ display/ led/ protocols/ 子目录）
│   └── boards/aitver/myesp32/s3-supermini/   板型文件 config.h/config.json/s3_supermini_board.cc
├── components/               对应官方 components/（esp_littlefs 本地组件）
├── wifi_config/              配网组件补丁（含 EnsurePortal() 与网页资源，板级目录为唯一源）
├── partitions/v2/            对应官方 partitions/（4m-s3-supermini.csv 分区表）
├── docs/                     文档（readme.md、wiring.md）
└── out/                      编译产物
```

| 板级目录 / 文件 | 编译时同步到本板 `.build/project/` 下的位置 | 说明 |
|---|---|---|
| `main/` 整棵源码树 | `main/` 同路径 | `build.sh` 按相对路径原样覆盖同步 |
| `main/boards/aitver/myesp32/s3-supermini/{config.h,config.json,s3_supermini_board.cc}` | `main/boards/aitver/myesp32/s3-supermini/` | 板型定义与板级实现（CMake `BOARD_DIR` 收集） |
| `wifi_config/*`（含 `wifi_manager.cc`） | `managed_components/78__esp-wifi-connect/` | 配网组件补丁（含 `EnsurePortal()` 修复与网页资源，板级目录为唯一源） |
| `../组件备份/s3-supermini/`（全量 75 个组件） | `managed_components/` 同路径 | 离线组件权威缓存，按版型隔离、全量编译不清空；`build.sh` 以 `dependencies.lock.s3` 白名单 + `.component_hash` 校验后恢复，缺/不符时联网下载并自动回填、清理残留 |
| `components/esp_littlefs/` | 工程根 `components/esp_littlefs/` | 自包含 LittleFS 组件 |
| `partitions/v2/4m-s3-supermini.csv` | `partitions/v2/` | 分区表 |
| `sdkconfig`、`dependencies.lock.s3` | 工程根 `sdkconfig`、`dependencies.lock` | 板级配置与离线锁（板级目录为唯一源） |

编译产物写入本目录 `out/4MB/`；构建日志写入 `<源码根>/.build/s3-supermini/build.log`。文件名带板型代号和烧录地址：`xiaozhi-esp32-s3-{bootloader-0x0,partition-table-0x8000,app-0x10000,generated-assets-0x38c000,full-0x0}.bin`。全量包另分发到 `/mnt/sdb1/esp32/666` 和 `/mnt/sdc1/xz/xiaozhi-esp32-radio`，目录不可用时告警跳过；不写其他板级目录。LFS 由固件挂载时初始化，不单独输出 bin。

## 商品来源

- 名称：esp32-s3 开发板 esp32 supermini 开发板 esp32开发板 wifi 蓝牙
- 分享链接：https://qr.1688.com/s/bLNLxAkH
- 分享文案标记：cz4860

> AI生成
