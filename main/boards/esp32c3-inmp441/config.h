
#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// Audio Configuration
// INMP441 Mic: 24kHz physical input
// Microphone audio resampled internally to 16kHz
// MAX98357A Speaker: 24kHz output
// Both devices use the same shared I2S clock

#define AUDIO_INPUT_SAMPLE_RATE  24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// I2S Configuration - Duplex mode with shared clocks
// ESP32-C3 has only ONE I2S peripheral
// Microphone and speaker share BCLK and WS

#define AUDIO_I2S_GPIO_WS   GPIO_NUM_1
#define AUDIO_I2S_GPIO_BCLK GPIO_NUM_2
#define AUDIO_I2S_GPIO_DIN  GPIO_NUM_8
#define AUDIO_I2S_GPIO_DOUT GPIO_NUM_3

// Button Configuration
#define BOOT_BUTTON_GPIO    GPIO_NUM_9

// LED Configuration
#define BUILTIN_LED_GPIO    GPIO_NUM_NC

// OLED Display Configuration
// SSD1306 128x64 via I2C

#define DISPLAY_SDA_PIN     GPIO_NUM_4
#define DISPLAY_SCL_PIN     GPIO_NUM_5
#define DISPLAY_WIDTH       128
#define DISPLAY_HEIGHT      64
#define DISPLAY_MIRROR_X    false
#define DISPLAY_MIRROR_Y    false

#endif // _BOARD_CONFIG_H_
