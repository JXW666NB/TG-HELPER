#include "../tg_paths.h"
/* Video recording to a file on the card, with the microphone as an audio track. */
#ifndef TG_REC_H
#define TG_REC_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int running;
    uint32_t frames;
    uint32_t audio_packets;
    uint64_t bytes;
    int err;
    char path[96];
} tgos_rec_info_t;

/* Start recording to path (on the card, e.g. TG_DIR_RECORDINGS "/clip.avi"). Returns 0 on success,
 * -1 on a setup failure, -2 if a recording is already running. */
int tgos_rec_start(const char *path);

/* Stop and finalise the container. Returns 0, or -2 when nothing was running. */
int tgos_rec_stop(void);

void tgos_rec_stats(tgos_rec_info_t *out);

#endif /* TG_REC_H */
