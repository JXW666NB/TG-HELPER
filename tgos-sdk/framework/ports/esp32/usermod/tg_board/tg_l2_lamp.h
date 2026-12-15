/* tg_l2_lamp - lamp actuators (WS2812 strip + servo). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
void tg_lamp_init(void);
void tg_lamp_apply(int power, int brightness, int angle, const char *color);
void tg_lamp_get_state(int *power, int *brightness, int *angle, const char **color);
/* 编码器（HW-040）手动控制：旋转调角度、按下开关灯 */
void tg_lamp_encoder_start(void);
int tg_lamp_get_angle(void);
int tg_lamp_get_power(void);
int tg_lamp_get_brightness(void);
#ifdef __cplusplus
}
#endif
