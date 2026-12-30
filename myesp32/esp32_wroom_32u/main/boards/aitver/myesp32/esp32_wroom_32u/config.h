#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// Main SoC: ESP32-WROOM-32U (classic ESP32 / Xtensa LX6, 4MB flash, no PSRAM).
// Board: standard ESP32 DevKit V1 30-pin layout with U.FL antenna connector.
// IMPORTANT: the "U" module has NO PCB antenna; an external U.FL antenna MUST be
// attached before powering on, otherwise WiFi range is poor and the PA may be damaged.
// Peripheral kit copied from aitver-c3-042-oled: INMP441 I2S mic + MAX98357A amp
// sharing BCLK/WS + SSD1306 OLED on I2C0. Voice assistant + network radio firmware.
#define AUDIO_INPUT_SAMPLE_RATE  16000
#define AUDIO_OUTPUT_SAMPLE_RATE 16000

// Classic ESP32 pin constraints observed here:
//   GPIO6..11   = internal SPI flash, never use
//   GPIO34/35/36/39 = input-only (GPIO34 is fine for I2S mic data)
//   GPIO0/2/12/15 = strapping pins (GPIO0 = BOOT, GPIO2 = LED, GPIO12 = flash voltage MTDI)
//   GPIO1/3     = UART0 console / USB-UART bridge
//   GPIO13/14   = display I2C0 SDA/SCL (SCL=14 avoids GPIO12 strapping brownout)
// All selected pins are broken out on the 30-pin DevKit V1 header.
#define DISPLAY_I2C_SDA_PIN GPIO_NUM_13
#define DISPLAY_I2C_SCL_PIN GPIO_NUM_14

// INMP441: SCK->GPIO26, WS->GPIO25, SD->GPIO34, L/R->GND (left channel)
// MAX98357A: BCLK->GPIO26, LRC->GPIO25, DIN->GPIO27
// Shared clocks: BCLK/SCK = GPIO26, LRC/WS = GPIO25 (NoAudioCodecDuplex, I2S0)
#define AUDIO_I2S_MIC_GPIO_SCK  GPIO_NUM_26
#define AUDIO_I2S_MIC_GPIO_WS   GPIO_NUM_25
#define AUDIO_I2S_MIC_GPIO_DIN  GPIO_NUM_34

#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_26
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_25
#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_27

// Default display: 0.91" SSD1306 OLED 128x32 (I2C addr 0x3C), full 128 columns visible.
// IDF's generic SSD1306 driver handles height=32 (MUX=0x1F, COM pins=0x02),
// and OledDisplay automatically selects SetupUI_128x32() for this size.
// DISPLAY_COLUMN_OFFSET=0 skips C3's 0.42" 72x40 special init parameters.
// To use a 0.96" 128x64 SSD1306 instead, just set DISPLAY_HEIGHT 64.
#define DISPLAY_WIDTH   128
#define DISPLAY_HEIGHT  32
#define DISPLAY_COLUMN_OFFSET 0
#define DISPLAY_MIRROR_X false
#define DISPLAY_MIRROR_Y false

// DevKit D2 blue LED on GPIO2 is ACTIVE LOW (anode to 3V3 via resistor, cathode to GPIO);
// verified on board: active-high config left it constantly lit with no visible blink.
// BOOT button on GPIO0 is active low with internal pull-up.
#define BUILTIN_LED_GPIO    GPIO_NUM_2
#define BOOT_BUTTON_GPIO    GPIO_NUM_0

#endif // _BOARD_CONFIG_H_
