/*
 * tg_display - C-level drawing API.
 *
 * The Python module exposes the same primitives; tg_shell (the C system UI)
 * uses this header to draw straight into the shared framebuffer, which keeps
 * the UI independent of the MicroPython interpreter.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Defaults are the glasses panel; a board with a different geometry (the lamp's 1.8" 160x128) defines these
 * before this header is included. */
#ifndef TG_DISP_W
#define TG_DISP_W 160
#endif
#ifndef TG_DISP_H
#define TG_DISP_H 80
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Bring up SPI + panel; idempotent. */
void tg_disp_open(void);

/* Raw framebuffer (RGB565, TG_DISP_W * TG_DISP_H). */
uint16_t *tg_disp_fb(void);

/* Mark a rectangle dirty and push everything dirty to the panel. */
void tg_disp_dirty(int x, int y, int w, int h);
void tg_disp_flush(void);

/* Primitives. bg < 0 means "leave background untouched". */
void tg_disp_fill(int x, int y, int w, int h, uint16_t color);
void tg_disp_bitmap(int x, int y, int w, int h, const uint16_t *px);
void tg_disp_bitmap_masked(int x, int y, int w, int h, const uint16_t *px, const uint8_t *mask);
void tg_disp_bitmap_masked_shrunk(int x, int y, int w, int h, int factor,
                                  const uint16_t *px, const uint8_t *mask);
void tg_disp_rect(int x, int y, int w, int h, uint16_t color);
void tg_disp_text(int x, int y, const char *s, uint16_t fg, int bg, int scale);
int tg_disp_text_width(const char *s, int scale);

#ifdef __cplusplus
}
#endif
