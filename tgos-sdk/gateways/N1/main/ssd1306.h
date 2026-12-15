/* SSD1306 128x64 over I2C for the TGOS N1 gateway.
 *
 * Classic ESP32 devkits use SDA=21 / SCL=22 by default; ESP32-C3 / ESP32-S3
 * Super Mini boards use ssd1306_init_auto() to scan common I2C pin pairs.
 * The font is the classic 5x7 ASCII table shifted one pixel for 6x8 cells,
 * plus the GB2312 Chinese bitmaps in tg_font_cn12.h / tg_font_cn16.h used by n1_ui.c.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns false when the panel does not answer (wiring/address problem) - the gateway keeps working without it. */
bool ssd1306_init(int sda_gpio, int scl_gpio, int i2c_addr);

/* Scan `pairs` (each {sda, scl}) for an SSD1306 at i2c_addr or 0x3D.
 * On success runs the init sequence, reports the used pins and returns true. */
bool ssd1306_init_auto(const int (*pairs)[2], int pair_count, int i2c_addr,
                       int *out_sda, int *out_scl);

void ssd1306_clear(void);
/* Draw one line of text (line 0..7), 6x8 cell, ASCII only. */
void ssd1306_text(int line, const char *text);
/* Push the internal buffer to the panel. */
void ssd1306_flush(void);
/* Push an external 8-page x 128-column framebuffer to the panel (used by n1_ui). */
void ssd1306_flush_raw(const uint8_t buf[8][128]);

#ifdef __cplusplus
}
#endif
