#ifndef TG_MP4_H
#define TG_MP4_H

#include <stdbool.h>
#include <stdint.h>

/* MP4 demuxer: enough of ISO base media to play an H.264 track with the hardware decoder. */

typedef struct {
    int width, height;
    uint32_t frames;
    int fps_num, fps_den;
    uint32_t duration_ms;
    int sps_len, pps_len;
    int nal_length_size;
    bool has_audio;
    char audio_codec[8];
} tg_mp4_info_t;

bool tg_mp4_open(const char *path);
void tg_mp4_close(void);
bool tg_mp4_info(tg_mp4_info_t *out);
int tg_mp4_read_sample(uint32_t index, uint8_t *dst, int cap);
uint32_t tg_mp4_sample_dts(uint32_t index);
const uint8_t *tg_mp4_sps(int *len);
const uint8_t *tg_mp4_pps(int *len);

#endif
