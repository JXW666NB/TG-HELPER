#ifndef TG_SR_H
#define TG_SR_H

#include <stdbool.h>
#include <stdint.h>

/* Load the vendor engine in the background and define the wake phrases. Never blocks
 * and never fails the system: if it cannot come up, the local model stays in charge. */
void tg_sr_start(void);

/* Feed 16 kHz mono samples; returns how many wake phrases were accepted. */
int tg_sr_feed(const int16_t *pcm, int n);

/* Start continuous listening: the engine then reads the microphone on its own. */
void tg_sr_start_task(void);

/* Non-zero when a wake phrase was accepted since the last call (and clears it). */
int tg_sr_take_hit(void);

/* ready / total hits / probability of the last hit (0..1000) / phrase index */
void tg_sr_status(int *ready, int *hits, int *score1000, int *phrase);

/* How much audio the engine has actually been given. */
void tg_sr_audio_stats(unsigned *chunks, unsigned *loud, int *level);

/* Best probability the engine has reported, and its last state. */
int tg_sr_last_prob(void);

/* The text the engine expects for phrase index (for logging and the console). */
const char *tg_sr_phrase(int index);

/* Free the wake engine's internal memory (plan A for video) and build it again afterwards. */
bool tg_sr_unload(void);
bool tg_sr_load(void);
bool tg_sr_unloaded(void);


/* Stop and restart listening: the assistant needs the microphone while it talks. */
void tg_sr_pause(void);
/* Destroy and recreate the wake engine, and bring the microphone back to its
 * power-on state. Used after an assistant turn. */
void tg_sr_restart(void);
void tg_sr_resume(void);
int tg_sr_paused(void);


/* Detection threshold, 0.05..0.95; lower hears faster, sloppier speech. */
int tg_sr_window_dump(int16_t *dst, int max_samples);
int tg_sr_use_phoneme(int idx);
int tg_sr_window_hits(void);
void tg_sr_set_highpass(float a);
float tg_sr_highpass(void);
void tg_sr_set_threshold(float value);
float tg_sr_threshold(void);


/* Run the decoder over a recorded buffer; returns the number of hits. */
int tg_sr_score(const int16_t *pcm, int samples, float *best_prob, int *hits);

#endif
