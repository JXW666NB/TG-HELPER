/*
 * tg_assistant - the voice assistant, in C.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * The assistant is a system application: it outranks every app, it owns the audio path
 * and it is the largest component in the system. It therefore lives here, in C, and not
 * in the MicroPython container - the container is only for third party apps. There is
 * no Python in this path at all; the whole turn (wake chime, recording, transcription,
 * streaming chat, streaming speech) runs in one FreeRTOS task.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    TG_AI_IDLE = 0,     /* nothing running */
    TG_AI_LISTEN = 1,   /* recording, waiting for the wearer to stop talking */
    TG_AI_THINK = 2,    /* transcription or model call in flight */
    TG_AI_SPEAK = 3,    /* the answer is being spoken */
    TG_AI_WORK = 4,     /* an agent tool is running: the assistant is doing, not talking */
} tg_ai_state_t;

/* Create the task and buffers once, early, while internal RAM is plentiful. */
void tg_ai_init(void);

/* Start a conversation. Safe to call from any task; returns immediately. */
void tg_ai_start(void);

/* Stop whatever is happening (a gesture, or leaving the page). */
void tg_ai_cancel(void);

bool tg_ai_running(void);
tg_ai_state_t tg_ai_state(void);

/* The reply accumulated so far, UTF-8, and a version that changes whenever it grows.
 * The shell reads this to wrap and scroll it; the buffer belongs to this module. */
const char *tg_ai_text(void);
uint32_t tg_ai_text_version(void);

/* Called by the shell when the assistant page is shown or hidden, so an answer that is
 * being spoken can be stopped when the wearer leaves. */
void tg_ai_page_visible(bool visible);

/* Store the assistant settings in NVS (called by the portal). */
bool tg_ai_config_ready(void);
    bool tg_ai_set_config(const char *key, const char *voice, const char *base, const char *model);

int tg_ai_diag_tls(void);

int tg_ai_year(void);

int tg_ai_diag_tts_ms(void);
int tg_ai_diag_tts_bytes(void);

/* Speak this text without recording anything. */
void tg_ai_say(const char *text);

int tg_ai_diag_tts_rate(void);
int tg_ai_diag_codec_rate(void);

int tg_ai_diag_rec_peak(void);
int tg_ai_diag_rec_mean(void);

const char *tg_ai_tts_err(void);

/* Run one turn from typed text: no microphone, answer spoken. */
/* Arm the camera for the next question: it will carry one photo. */
void tg_ai_attach_photo(void);

void tg_ai_ask(const char *text);

/* Drop the stored conversation: called when the assistant page is left. */
void tg_ai_forget(void);

int tg_ai_diag_vad_floor(void);
int tg_ai_diag_vad_thr(void);

/* Stop the spoken answer and listen again, keeping the session. */
void tg_ai_barge_in(void);
