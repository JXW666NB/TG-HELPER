/* SSD1306 128x64 over I2C for the TGOS N1 gateway.
 *
 * Classic ESP32 devkits use SDA=21 / SCL=22 by default; both are configurable in n1_main.c. The font is the
 * classic 5x7 ASCII table shifted one pixel for 6x8 cells - enough for IP, time and device counts.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns false when the panel does not answer (wiring/address problem) - the gateway keeps working without it. */
bool ssd1306_init(int sda_gpio, int scl_gpio, int i2c_addr);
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
