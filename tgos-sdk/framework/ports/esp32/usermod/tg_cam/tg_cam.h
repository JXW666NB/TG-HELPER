#ifndef TG_CAM_H
#define TG_CAM_H

#include <stdint.h>
#include <stdbool.h>

/* Start the MIPI-CSI camera. Safe to call when no sensor is fitted: it logs the SCCB probe
 * result and returns -1 instead of blocking or restarting the board. Returns 0 when the
 * device is streaming. */
/* Declare what the caller will ask for, so the right node is opened. */
void tgos_cam_prefer_format(uint32_t pixfmt);

int tgos_cam_start(void);

/* Copy one JPEG frame into out. Returns the frame size, or -1. */
/* warmup: frames to discard first (0 for a running stream). */
int tgos_cam_shot_ex(uint8_t *out, int cap, int warmup);

int tgos_cam_shot(uint8_t *out, int cap);

/* Borrow the mapped frame instead of copying it, then give it back. */
int tgos_cam_frame_peek(const uint8_t **out, int *len);
void tgos_cam_frame_release(void);

/* Rotate an RGB565 frame a quarter turn clockwise (w/h swap). */
/* Restart the stream in another pixel format (sizes are negotiated). */
int tgos_cam_set_format(int want_w, int want_h, uint32_t pixfmt);

int tgos_cam_width(void);
int tgos_cam_height(void);

/* Row stride the driver actually uses for the captured frames. */
int tgos_cam_stride(void);

int tgos_cam_rotate90cw(const uint8_t *src, int w, int h, uint8_t *dst);

void tgos_cam_stop(void);

/* Limit the automatic exposure (microseconds) so dim light cannot drop the frame rate to
 * one per second. 0 restores the long default, which a still photo wants. */
int tgos_cam_set_exposure_cap(int max_exposure_us);   /* returns applied us, or -1 */

/* Human-readable state: "not started", "ready", or the last failure. */
const char *tgos_cam_state(void);

/* Last error code (0 when none). */
int tgos_cam_err(void);

/* Start the camera in the background, non-blocking. */
void tgos_cam_auto_start(void);

/* Comma separated list of /dev entries the video driver registered. */
int tgos_cam_devices(char *out, int cap);

/* Bring-up report: init result and per-node errno. */
const char *tgos_cam_probe(void);

/* One camera, one owner.
 *
 * The device has a single MIPI-CSI pipeline and two possible consumers: the camera application and the phone mirror
 * stream. Starting it twice made the board loop "registered cam" and restart. Every consumer goes through these two
 * calls instead of touching tgos_cam_start()/tgos_cam_stop() directly.
 *
 * Policy: whoever asks while the camera is idle gets it; a second consumer is refused rather than fighting for it, and
 * the holder releases when it is done so the idle camera can be powered down. */
int tg_cam_share_acquire(const char *who);    /* 0 on success, -1 when another consumer holds it */
void tg_cam_share_release(const char *who);
const char *tg_cam_share_owner(void);         /* NULL when free */

#endif
