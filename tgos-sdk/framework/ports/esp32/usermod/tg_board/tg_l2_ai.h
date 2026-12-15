/* tg_l2_ai - on-device assistant (button triggered conversation). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
void tg_l2_ai_start(void);
void tg_l2_ai_listen_stop(void);
void tg_l2_ai_listen_start(void);
void tg_l2_ai_ui_open(void);
bool tg_l2_ai_listening(void);
void tg_l2_ai_record_async(void);
void tg_l2_ai_set_rec_seconds(int sec);
int tg_l2_ai_last_wav(uint8_t *out, int cap);
void tg_l2_ai_ask_async(const char *text);
void tg_l2_ai_converse(void);
#ifdef __cplusplus
}
#endif
