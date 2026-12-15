/* TGOS N1 OLED UI (SSD1306 128x64): boot splash + clock/weather/devices/network pages.
 *
 * The UI is pure drawing/state-machine code; n1_main.c fills n1_ui_state_t via n1_ui_snapshot().
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N1_UI_MAX_CHILDREN 4

typedef struct {
    char name[32];
    char kind[16];
    bool online;
    bool generic;          /* true = migrated non-TGOS JSON device (no online probe; proto tells transport) */
    char proto[12];        /* serial/udp/tcp/mqtt/... for generic devices */
} n1_ui_child_t;

typedef struct {
    int wifi_status;                 /* 0 no creds, 1 connecting, 2 connected */
    char ip[16];
    char ssid[33];
    int rssi;                        /* dBm, 0 when unknown */

    bool bound;                      /* bound to TG Home (PC) */
    int children_count;              /* total children (may exceed N1_UI_MAX_CHILDREN) */
    int children_online;
    n1_ui_child_t children[N1_UI_MAX_CHILDREN];

    bool weather_ok;
    char weather_temp[8];            /* "-1", "12" ... */
    char weather_cond[24];           /* "OVERCAST" ... */
    char weather_hum[8];             /* "35%" */
    char weather_wind[12];           /* "8KM/H" */
} n1_ui_state_t;

/* Implemented in n1_main.c: copy the current gateway/weather state under lock. */
void n1_ui_snapshot(n1_ui_state_t *out);

/* Start the OLED UI task. If the panel does not answer, logs a warning and returns; gateway keeps running. */
void n1_ui_start(int sda_gpio, int scl_gpio, int i2c_addr);

#ifdef __cplusplus
}
#endif
