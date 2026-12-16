/* tg_l2_music - online music for the lamp's built-in TGAI.
 *
 * Search (NetEase public search API, plain HTTP) -> pick the first playable result
 * (outer URL redirects to a CDN MP3) -> stream + decode with minimp3 -> 32 kHz mono
 * PCM into the shared audio mixer in tg_l2_audio.c.
 *
 * Playback runs in its own task, so it keeps playing when the assistant page closes.
 * ASR recording pauses it; TTS is mixed on top while the mixer lowers music volume.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    TG_MUSIC_STOPPED = 0,
    TG_MUSIC_SEARCHING = 1,
    TG_MUSIC_PLAYING = 2,
    TG_MUSIC_PAUSED = 3,
    TG_MUSIC_ERROR = 4,
};

void tg_l2_music_init(void);

/* Search + start playing; returns true when the stream is open (blocks a few seconds). */
bool tg_l2_music_play(const char *query);

/* action: pause / resume / toggle / stop / status. Returns current state. */
int tg_l2_music_control(const char *action);

/* Home-screen double-click: pause <-> resume. Returns true when the state changed. */
bool tg_l2_music_toggle(void);

/* Copy current track/state (any out pointer may be NULL). Returns state. */
int tg_l2_music_status(char *title, size_t title_cap, char *artist, size_t artist_cap, int *state);

/* Copy the provider name of the current/last track: "netease", "kuwo", "kugou". */
void tg_l2_music_source(char *source, size_t source_cap);

/* ASR pause hooks: music stops while the microphone is recording, resumes afterwards. */
void tg_l2_music_asr_begin(void);
void tg_l2_music_asr_end(void);

#ifdef __cplusplus
}
#endif
