/*
 * tg_audio_out - the single owner of the output path. See tg_audio_out.c for the reasoning.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

/* Priorities. Higher wins when two streams have data at the same time. */
#define TG_AO_PRIO_ALERT   30     /* a warning the wearer must hear */
#define TG_AO_PRIO_SPEECH  20     /* the assistant talking */
#define TG_AO_PRIO_APP     10     /* an application playing media */
#define TG_AO_PRIO_UI       5     /* chimes and blips */

/* Hand the manager the three hardware calls it needs. Call once at boot. */
int tg_ao_start(int (*hw_open)(int rate), int (*hw_write)(const int16_t *pcm, int samples),
                void (*hw_close)(void));

/* Open a stream. Returns a handle, or -1 when the manager is not running or is full. */
int tg_ao_open(const char *name, int rate, int prio);

/* Queue PCM. Blocks (a little at a time) while this stream's buffer is full. */
int tg_ao_write(int h, const int16_t *pcm, int samples);

/* How many samples are still queued for this stream. */
int tg_ao_queued(int h);

/* Wait until everything written so far has been played. */
void tg_ao_drain(int h);

/* Close the stream and free its buffer. */
void tg_ao_close(int h);

/* Stop the manager (shutdown path only). */
void tg_ao_stop(void);

/* Samples handed to the codec since boot, and how many streams exist. */
unsigned long tg_ao_written(void);
int tg_ao_streams(void);

/* Name of the stream that is currently being played, or "-". */
const char *tg_ao_active(void);

/* The rate the output manager opened the hardware at, or 0 when it has not opened it yet. */
int tg_ao_hw_rate(void);

/* Tell the manager the device really runs at this rate now (someone reconfigured the codec). */
void tg_ao_set_hw_rate(int rate);
