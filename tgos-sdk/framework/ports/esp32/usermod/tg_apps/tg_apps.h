/* TGOS system applications: camera, gallery, recorder. */
#ifndef TG_APPS_H
#define TG_APPS_H

#include <stdbool.h>

typedef enum {
    TG_APP_CAMERA = 0,
    TG_APP_GALLERY,
    TG_APP_RECORDER,
} tg_app_id_t;

/* Enter one application: resets its state and prepares the hardware it needs. */
bool tg_app_open(tg_app_id_t id);

/* Draw the current application frame and push it to the panel. */
void tg_app_draw(void);

/* Handle one gesture. Returns true when the application consumed it; false means the shell
 * should treat it as navigation. */
bool tg_app_gesture(const char *gesture);

/* An application may claim a gesture the shell would otherwise use to leave the page. */
bool tg_app_claim_gesture(const char *g);


/* Periodic refresh for screens with a moving clock. */
void tg_app_tick(void);

/* Leave: stops anything still running (a recording, for example). */
void tg_app_close(void);

/* True while the application must not be interrupted (saving a photo, playing the
 * shutter animation). The shell ignores exit gestures during that window. */
bool tg_app_busy(void);

#endif /* TG_APPS_H */
