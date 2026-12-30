#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// Main SoC: ESP32-C3FH4/FN4 (QFN32, 4MB embedded flash) - standard ESP32-C3
// pin behavior, pin-compatible with all standard ESP32-C3 designs.
// Audio: INMP441 I2S mic + MAX98357A amp, no codec chip.
// Mic and amp share the I2S bit/word clocks to save GPIOs.
#define AUDIO_INPUT_SAMPLE_RATE  16000
#define AUDIO_OUTPUT_SAMPLE_RATE 16000

// Onboard SSD1306 0.42" OLED (72x40, addr 0x3C) is hard-wired on this board
// to SDA=GPIO5, SCL=GPIO6 (confirmed against Aitver/01space/Abrobot pinout
// docs). GPIO8 = onboard LED, GPIO9 = BOOT. Silkscreen "SDA/SCL" labels at
// GPIO8/9 are alternate function labels, NOT the OLED wiring.
#define DISPLAY_I2C_SDA_PIN GPIO_NUM_5
#define DISPLAY_I2C_SCL_PIN GPIO_NUM_6

// ESP32-C3 has a single I2S controller (I2S0), so mic and amp share BCLK/WS.
// INMP441: SCK->GPIO1, WS->GPIO0, SD->GPIO3, L/R->GND (left channel).
// MAX98357A: BCLK->GPIO1, LRC->GPIO0, DIN->GPIO2.
// Shared clocks: BCLK/SCK = GPIO1, LRC/WS = GPIO0.
// Note: GPIO2 is a strapping pin; used as amp DIN (output), keep it high at
// power-up (MAX98357A DIN is an input, so it will not pull GPIO2 low).
#define AUDIO_I2S_MIC_GPIO_SCK  GPIO_NUM_1
#define AUDIO_I2S_MIC_GPIO_WS   GPIO_NUM_0
#define AUDIO_I2S_MIC_GPIO_DIN  GPIO_NUM_3

// MAX98357A: BCLK/LRC shared with mic, DIN on its own pin
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_1
#define AUDIO_I2S_SPK_GPIO_LRCK  GPIO_NUM_0
#define AUDIO_I2S_SPK_GPIO_DOUT  GPIO_NUM_2

#define DISPLAY_WIDTH   72
#define DISPLAY_HEIGHT  40
// The 72x40 glass sits at columns 28..99 of a 128-column SSD1306 controller
// (Zephyr esp32c3_042_oled.dts: segment-offset = <28>). IDF's generic SSD1306
// panel driver starts at column 0, so shift the draw window by this offset.
#define DISPLAY_COLUMN_OFFSET 28
#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y true

#define BUILTIN_LED_GPIO    GPIO_NUM_8
#define BOOT_BUTTON_GPIO    GPIO_NUM_9

#endif // _BOARD_CONFIG_H_
