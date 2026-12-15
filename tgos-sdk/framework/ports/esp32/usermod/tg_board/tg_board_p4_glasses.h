/* TG GLASS ULTRA (ESP32-P4) - values verified on the hardware. */
#pragma once

/* Panel: 0.96" ST7735S, 132x162 GRAM driven as 160x80 landscape. */
#define TG_W 160
#define TG_H 80

#define TG_PIN_SCL 20
#define TG_PIN_SDA 21
#define TG_PIN_CS  22
#define TG_PIN_DC  23
#define TG_PIN_RST (-1)      /* reset is tied to the board rail */
#define TG_PIN_BL  (-1)      /* backlight is not driven by a GPIO */

#define TG_X_OFFSET 1
#define TG_Y_OFFSET 26
#define TG_MADCTL 0x28

/* Panel SPI clock. */
#define TG_SPI_HZ 40000000

/* This panel needs its inversion switched on (verified with a colour bar). */
#define TG_INVERT 1       /* MV + BGR, verified with a colour bar */

/* Audio: ES-series codec on I2C + I2S (see tg_audio.c). */
#define TG_AUDIO_CODEC_I2C_SDA 8
#define TG_AUDIO_CODEC_I2C_SCL 9
