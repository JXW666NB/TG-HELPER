/* TG 智能台灯 L2 (ESP32-S3) - 1.8" ST7735S wired by the user.
 *
 *   display: SCL=18  SDA=15  RES=16  DC=17  CS=19   (backlight to be confirmed)
 *
 * NOTE: GPIO19 is the S3 native-USB D- line. This works only when the board is flashed over a UART bridge
 * (CH340/CP210x). If the board uses native USB, move CS to a free pin here and rewire.
 */
#pragma once

/* Panel: 1.8" ST7735S, 128x160 native, used as 160x128 landscape. */
#define TG_W 160
#define TG_H 128

#define TG_PIN_SCL 18
#define TG_PIN_SDA 15
#define TG_PIN_CS  19
#define TG_PIN_DC  17
#define TG_PIN_RST 16
#define TG_PIN_BL  21        /* PWM dimming; set -1 when the backlight is tied to 3V3 */

#define TG_X_OFFSET 0
#define TG_Y_OFFSET 0
/* MV (0x20) = landscape + MX (0x40). BGR (0x08) was cleared after the panel showed red and blue swapped. */
#define TG_MADCTL 0x60

/* 20 MHz first: long jumper wires and a breadboard make 40 MHz unreliable (white panel). */
#define TG_SPI_HZ 10000000

/* The 1.8" panel is normal polarity: INVON made black look white, so the lamp disables inversion. */
#define TG_INVERT 0

/* Peripherals (L2) - drivers arrive in the next step, values fixed here once verified. */
#define TG_LED_STRIP_GPIO 4
#define TG_SERVO_GPIO     5

/* Audio: INMP441 microphone (I2S RX) + MAX98357A amplifier (I2S TX). */
#define TG_MIC_BCLK 6
#define TG_MIC_WS   7
#define TG_MIC_DIN  8
#define TG_AMP_BCLK 13
#define TG_AMP_LRC  14
#define TG_AMP_DIN  12
#define TG_AMP_SD   10    /* 输出高 = 使能功放 */
#define TG_AMP_GAIN 11    /* 输出高 = 大增益 */
#define TG_AMP_PWR  9     /* 功放供电使能，低电平有效 */
#define TG_AMP_MISC 46    /* 辅助供电脚，输出高 */

/* Optional gesture sensor (PAJ7620) on I2C. */
#define TG_ENC_A  41     /* HW-040 CLK */
#define TG_ENC_B  42     /* HW-040 DT  */
#define TG_ENC_SW 40     /* HW-040 button */

#define TG_GESTURE_I2C_SDA 41
#define TG_GESTURE_I2C_SCL 42
