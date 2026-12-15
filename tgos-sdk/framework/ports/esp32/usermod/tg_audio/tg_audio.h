#ifndef TG_AUDIO_H
#define TG_AUDIO_H

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bring up the codec and I2S at the given capture rate (default 16000). */
/* Throw the audio path away and bring it up again from scratch. */
void tg_audio_set_volume(int volume);
int tg_audio_volume(void);
bool tg_audio_restart(int rate);
bool tg_audio_init(int rate);

/* Switch the sample rate (TTS comes back at 24000). */
bool tg_audio_set_rate(int rate);

/* Root-mean-square and peak of the last `ms` of microphone audio. */
void tg_audio_level(int ms, int *rms, int *peak);

/* Play a sine tone: proves the DAC, the codec configuration and the amplifier. */
int tg_audio_tone(int freq, int ms);

/* Play raw 16-bit mono PCM at the current rate. Returns bytes written. */
int tg_audio_play(const int16_t *pcm, int samples);

/* Capture raw 16-bit mono PCM at the current rate. Returns samples read. */
/* sub: 0 = wake engine / legacy, 1 = recorder. Both see the same audio. */
int tg_audio_capture_sub(int sub, int16_t *dst, int samples);

/* Discard buffered audio for one subscriber (used between assistant turns). */
void tg_audio_drain(int sub);

/* Register a level source so measuring never reads the I2S channel. */
void tg_audio_set_level_source(void (*fn)(int *rms, int *peak));
int tg_audio_reg_read(int reg, int *val);
int tg_audio_reg_write(int reg, int val);
int tg_audio_hub_lost(int sub);
int tg_audio_hub_running(void);

int tg_audio_capture(int16_t *dst, int samples);

/* Enable the capture channel if something disabled it. */
void tg_audio_rx_ensure(void);

/* diagnostics */
int tg_audio_last_read_error(void);
void tg_audio_raw_level(int ms, int *rms, int *peak);

/* Serialise a whole codec operation (probe, HTTP audio call). */
void tg_audio_lock(void);
void tg_audio_unlock(void);

/* Current codec sample rate, or 0 when not open. */
int tg_audio_rate(void);

/* Play mono PCM of any rate, resampled to the codec rate. */
int tg_audio_play_rate(const int16_t *pcm, int samples, int from_rate);

/* Streaming playback: open a stream at `rate`, write PCM blocks as they arrive (blocks when
 * the output ring is full), then drain. Same mixer/priority as tg_audio_play_rate. */
int tg_audio_speech_open(int rate);
int tg_audio_speech_write(int h, const int16_t *pcm, int samples);
void tg_audio_speech_drain(int h);

int tg_audio_chime(void);
int tg_audio_listen_ex(int16_t *dst, int max_samples, int gate, int silence_ms,
                       int no_speech_ms, void (*on_level)(int rms, void *user), void *user);
int tg_audio_listen(int16_t *dst, int max_samples, int gate, int silence_ms,
                    void (*on_level)(int rms, void *user), void *user);

void tg_audio_idle(void);

void tg_audio_release(void);

/* Keep the audio hub (single reader of the mic channel) running. */
void tg_audio_hub_keepalive(void);
void tg_audio_shutdown(void);

void tg_audio_last_recording(int *peak, int *mean);

void tg_audio_last_recording_ex(int *peak, int *mean, int *speech_ms, int *total_ms);

void tg_audio_rec_vad(int *floor_rms, int *threshold);
/* Microphone gain in dB (default 18; higher clipped the ADC). */
void tg_audio_set_in_gain(float db);
float tg_audio_in_gain(void);
#endif
