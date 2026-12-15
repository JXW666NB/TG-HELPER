/* TGOS vision: camera frame -> JPEG (and base64) for the assistant. */
#ifndef TG_VISION_H
#define TG_VISION_H

#include <stdint.h>

/* Capture one frame and turn it the right way up into an internal buffer.
 * force: reserved for now (a fresh frame is always taken). Returns 0 on success. */
int tg_vision_capture(int *w_out, int *h_out);

/* Capture, downscale so the long side is at most max_side, and encode as JPEG.
 * Returns the JPEG length and stores a PSRAM buffer in *out (caller frees with heap_caps_free). */
int tg_vision_jpeg(int max_side, int quality, uint8_t **out, int *out_w, int *out_h);

/* Base64 of a buffer, NUL terminated, PSRAM (caller frees). */
int tg_vision_base64(const uint8_t *data, int len, char **out);

#endif /* TG_VISION_H */
