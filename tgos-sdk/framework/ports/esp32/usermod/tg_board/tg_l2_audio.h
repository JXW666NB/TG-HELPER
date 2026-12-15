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

/* ---- music mixer (32 kHz mono, background music under TTS/ASR) ---- */
/* Write music PCM into the mixer ring. Returns >0 written, 0 = ring full/held
 * (paused or ASR), -1 = mixer unavailable. Never blocks. */
int tg_audio_music_write(const int16_t *pcm, int samples);
/* Discard buffered music PCM (call while stopped, before starting a new track). */
void tg_audio_music_reset(void);
/* stopped=1: reject/discard music (stop or replace track); stopped=0: allow. */
void tg_audio_music_set_stopped(int stopped);
/* user_paused or asr_paused: hold music consumption (pause, resume at same position). */
void tg_audio_music_set_paused(int user_paused, int asr_paused);

/* weak: defined in audio, may be absent on other boards */

#ifdef __cplusplus
}
#endif
