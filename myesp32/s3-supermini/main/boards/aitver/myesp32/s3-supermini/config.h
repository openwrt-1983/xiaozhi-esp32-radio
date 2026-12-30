#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// Main SoC: ESP32-S3-WROOM-1-N4R2 (4MB Flash + 2MB PSRAM, Xtensa LX7 dual-core 240MHz)
// Audio: ES8311 + NS4150B Codec 音频模块；用 Es8311AudioCodec 经 I2C(OLED 共用总线) 配置 ES8311
// mic 与 amp 共享 SCLK(9) / LRCK(11) → 单控制器全双工 Duplex
// 接线权威表见同目录 wiring.md
#define AUDIO_INPUT_SAMPLE_RATE  24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// 板子丝印：8=MCLK 9=SCLK 10=DOUT 11=LRCK 12=DIN
// 【xg4 试接】用户要求软件对调这两条数据线做验证（物理线序不变）：
// MIC_DIN 由 12→10、SPK_DOUT 由 10→12。若验证有效再定最终方案。
// 麦克风输入：SCK=9 WS=11 SD=10
#define AUDIO_I2S_MIC_GPIO_SCK  GPIO_NUM_9
#define AUDIO_I2S_MIC_GPIO_WS   GPIO_NUM_11
#define AUDIO_I2S_MIC_GPIO_DIN  GPIO_NUM_10

// 功放输出：BCLK=9 LRCK=11（与 mic 共享）DOUT=12
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_9
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_11
#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_12

// 板子引出主时钟（ES8311 需要 MCLK，接 GPIO8）
#define AUDIO_I2S_GPIO_MCLK      GPIO_NUM_8

// ES8311 I2C 地址（8-bit 0x30，驱动内部右移得 7-bit 0x18）与功放 PA 脚（模块未引出，NC）
#define AUDIO_CODEC_ES8311_ADDR  0x30
#define AUDIO_CODEC_PA_PIN       GPIO_NUM_NC

// SSD1315 OLED（I2C，128x64）—— 丝印：1=SCL 2=SDA（外接 1.3" 四脚 OLED）
// 注意：IDF 无 SSD1315 专用驱动，用 SSD1306 驱动（命令集兼容：显示/对比度/镜像/GDDRAM 一致）；
// 若烧录后屏不亮/花屏，再写 SSD1315 定制初始化（去 0x8D 电荷泵等差异命令）
#define DISPLAY_I2C_SDA_PIN     GPIO_NUM_2
#define DISPLAY_I2C_SCL_PIN     GPIO_NUM_1

#define DISPLAY_WIDTH   128
#define DISPLAY_HEIGHT  64
#define DISPLAY_COLUMN_OFFSET 0
#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y true

// 丝印：4 5 6 7 = 四个按键（低电平有效，按下接地）
#define KEY1_GPIO               GPIO_NUM_4
#define KEY2_GPIO               GPIO_NUM_5
#define KEY3_GPIO               GPIO_NUM_6
#define KEY4_GPIO               GPIO_NUM_7

#define BUILTIN_LED_GPIO        GPIO_NUM_NC
#define BOOT_BUTTON_GPIO        GPIO_NUM_0

#endif // _BOARD_CONFIG_H_
