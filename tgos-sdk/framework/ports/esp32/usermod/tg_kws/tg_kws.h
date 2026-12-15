#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Build the mel filterbank and allocate the activation buffers. */
bool tg_kws_init(void);

/* Score one 2 s, 16 kHz, mono window: 1.0 means the wake word is present. */
float tg_kws_score(const int16_t *pcm, int samples);

/* How long the last score took, in milliseconds. */
int tg_kws_last_cost_ms(void);

/* Record, gate on level, score. Returns 1 = scored, 0 = quiet, <0 = error. */
int tg_kws_probe(float *score, int *rms_out);

bool tg_kws_preinit(void);

int tg_kws_capture(int16_t *dst, int max_samples);

/* The adaptively tracked room level, for callers that gate on it. */
int tg_kws_floor(void);

void tg_kws_speech(float *zcr, float *hf, int *rejected);

const int16_t *tg_kws_last_window(int *n, int *seq);
