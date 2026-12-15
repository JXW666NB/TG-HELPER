/* tg_l2_ui - boot animation and home screen for the lamp. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void tg_l2_ui_start(void);
void tg_l2_ui_ai_state(int state, int level);
void tg_l2_ui_ai_page(int on);
void tg_l2_ui_ai_line(const char *who, const char *text);
bool tg_l2_ui_ai_visible(void);
void tg_l2_ui_ai_scroll(int detents);
void tg_l2_ui_ai_touch(void);
void tg_l2_ui_ai_countdown(int sec);
void tg_l2_ui_ai_exit(void);

#ifdef __cplusplus
}
#endif
