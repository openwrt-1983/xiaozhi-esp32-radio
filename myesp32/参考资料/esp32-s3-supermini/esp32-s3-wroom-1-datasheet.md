# ESP32-S3-WROOM-1 模组数据手册（官方摘录）

> 来源：乐鑫官方 ESP32-S3-WROOM-1 数据手册（用户从官网获取，2026-12-25 归档）
> 用途：s3_supermini 板级适配官方依据

## 处理器

- Xtensa® 32 位 LX7 双核微处理器，主频最高 240 MHz
- 支持单精度浮点运算单元（FPU）

## 存储配置

- 内置 384 KB ROM
- 512 KB SRAM
- 16 KB RTC SRAM
- 封装内叠封：4 MB Flash 与 2 MB PSRAM

## 无线通信

- 2.4 GHz Wi-Fi（IEEE 802.11b/g/n，数据速率最高 150 Mbps）
- Bluetooth 5（LE）低功耗蓝牙

## 与板级适配的关系

- 确认本板为 ESP32-S3-WROOM-1-N4R2（4MB Flash + 2MB PSRAM「4+2」）
- 双核 240MHz + FPU：音频重采样/解码算力充裕
- 2MB PSRAM：AAC 解码器 51.2KB 连续内存死结（C3 板无解）在本板直接解开
- Wi-Fi 150Mbps + BT5：电台流播放 + 蓝牙双链路无压力

> AI生成
