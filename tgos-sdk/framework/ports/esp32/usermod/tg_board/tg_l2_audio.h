/* tg_l2_audio - mic + amplifier. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void tg_audio_boot_init(void);
void tg_audio_play_pcm(const int16_t *pcm, int samples);
int tg_audio_record(int16_t *out, int samples);
void tg_ai_wake_request(void);

/* weak: defined in audio, may be absent on other boards */

#ifdef __cplusplus
}
#endif
