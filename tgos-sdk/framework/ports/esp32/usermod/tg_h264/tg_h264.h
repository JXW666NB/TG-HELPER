#ifndef TG_H264_H
#define TG_H264_H

#include <stdbool.h>
#include <stdint.h>

/* Software H.264 (Baseline) decoding to RGB565 for the panel. */

bool tg_h264_open(void);
void tg_h264_close(void);
/* Feed one NAL unit (no start code, no length prefix). 1 = picture ready, 0 = consumed, <0 = error. */
int tg_h264_nal(const uint8_t *nal, int len);
int tg_h264_nal_ex(const uint8_t *nal, int len, int stream_w, int stream_h);
/* Convert an AVCC sample (length-prefixed NALs) to Annex-B and decode it as one access unit. */
int tg_h264_feed_sample(const uint8_t *avcc, int len, int nal_prefix, int stream_w, int stream_h);
int tg_h264_frames(void);
bool tg_h264_to_rgb565(uint16_t *dst, int dst_w, int dst_h);

#endif
