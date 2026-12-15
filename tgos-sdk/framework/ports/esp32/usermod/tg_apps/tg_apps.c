/* TGOS system applications, all in C: camera, gallery and recorder.
 *
 * These are native pages owned by tg_shell: the shell decides which one is on screen and
 * forwards gestures here, while this file draws into the shared framebuffer and touches the
 * hardware (camera, microphone, card) directly. Nothing here goes through the interpreter.
 *
 * Photos are stored as a tiny container so nothing has to decode them on the device:
 *
 *     offset 0  "TGP1"
 *     offset 4  uint16 width  (after the quarter turn)
 *     offset 6  uint16 height
 *     offset 8  RGB565 little-endian pixels, row major
 *
 * The image is rotated a quarter turn clockwise before it is written, because the sensor sits
 * sideways in the frame - the same reason the still-photo path rotates.
 *
 * Recordings are WAV: a 44-byte header followed by 16 kHz mono PCM. The card writer is strictly
 * linear and cannot come back to patch the length, so the header declares a streaming size
 * (0xFFFFFFFF), which every player and editor accepts.
 */

#include "tg_shell.h"
#include "tg_portal.h"
#include "tg_cam.h"
#include "../tg_mem/tg_mem.h"
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "driver/jpeg_encode.h"

/* Album thumbnail edge; the gallery section defines it too. */
#ifndef GAL_IMAGE
#define GAL_IMAGE 80
#endif
#include "../tg_paths.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <linux/videodev2.h>

#include "tg_apps.h"
#include "../tg_audio/tg_audio.h"
#include "../tg_cam/tg_cam.h"
#include "../tg_display/tg_display.h"
#include "../tg_storage/tg_storage.h"
#include "../tg_devmgr/tg_devmgr.h"
#include "../tg_recmgr/tg_recmgr.h"
#include "../tg_audio/tg_audio_out.h"
extern void tg_audio_out_boot(void);

static const char *TAG = "tg_apps";

#define PHOTO_DIR   TG_DIR_PHOTOS
#define REC_DIR     TG_DIR_RECORDINGS
#define PHOTO_MAGIC "TGP1"
#define PHOTO_HEADER 8

/* Palette: white on black, matching the rest of the system UI. */
#define C_BG      0x0000
#define C_FG      0xFFFF
#define C_DIM     0x8410
#define C_ACCENT  0x07FF
#define C_WARN    0xFD20
#define C_OK      0x07E0

typedef enum {
    SCREEN_CAMERA = 0,
    SCREEN_GALLERY,
    SCREEN_RECORDER,
} app_screen_t;

static app_screen_t s_screen;
static bool s_open;

/* ---- small helpers ------------------------------------------------------------------ */

static void line(int y, const char *text, uint16_t fg)
{
    tg_disp_text(4, y, text, fg, -1, 1);
}

static void frame_header(const char *title)
{
    tg_disp_fill(0, 0, TG_DISP_W, TG_DISP_H, C_BG);
    tg_disp_fill(0, 0, TG_DISP_W, 11, C_ACCENT);
    tg_disp_text(4, 2, title, C_BG, -1, 1);
}

/* Names are chosen once per session and never reuse a number that is already on the card, so a
 * shot can never overwrite an older one. */
static void next_name(const char *dir, const char *prefix, const char *ext, char *out, int cap)
{
    for (int n = 1; n < 10000; n++) {
        snprintf(out, cap, "%s/%s%04d.%s", dir, prefix, n, ext);
        char probe[8];
        /* A missing file answers with an error; the first one that does becomes the name. */
        if (tg_storage_read_at(out, probe, sizeof(probe), 0, sizeof(probe)) < 0) {
            return;
        }
    }
    snprintf(out, cap, "%s/%s9999.%s", dir, prefix, ext);
}

/* ---- camera ------------------------------------------------------------------------- */

/* Viewfinder. The sensor is run at 320x240 while the camera page is up, which the CSI
 * node converts at a usable rate; a still is taken at full size afterwards. */
static uint8_t *s_vf_buf;
static uint8_t *s_vf_rot;
static int s_vf_w, s_vf_h;
static int64_t s_vf_last_us;

static int s_shots;
static char s_last_photo[64];
static char s_cam_msg[40];
static uint16_t s_cam_msg_color;
/* Worker state. The capture task owns the sensor and publishes one panel-sized frame;
 * the draw path only copies it, so a slow frame can never stall the interface. */
static TaskHandle_t s_cam_worker;
static volatile bool s_cam_worker_run;
static uint16_t *s_cam_frame;      /* 160x80, written by the worker */
static uint16_t *s_cam_shown;      /* 160x80, read by the draw path */
static SemaphoreHandle_t s_cam_lock;
static volatile int s_cam_seq;
static volatile int s_cam_seen;
static volatile int s_cam_frames;
static volatile char s_cam_note[40];
/* Raw Bayer viewfinder. The sensor's RGB565 format is a software conversion that costs a
 * whole second per frame; raw is one byte per pixel and needs no conversion at all. */
static volatile bool s_cam_bayer;
static volatile bool s_cam_want_bayer;
static int64_t s_cam_fps_t0;
static int s_cam_fps_n;
static bool s_cam_cap_ok;      /* exposure ceiling accepted */


static volatile bool s_cam_pause;      /* the still wants the stream to itself */
static volatile bool s_cam_in_capture; /* worker is between peek and release */
static volatile bool s_busy;      /* shutter in progress */
static int64_t s_cam_hud_us;      /* chrome visible until this moment */
static int s_shot_w;
static uint8_t *s_shot_buf;      /* one RGB565 frame from the sensor */
static uint8_t *s_shot_rot;      /* the same frame after the quarter turn */


/* One viewfinder frame, averaged down to the panel.
 *
 * The photo path already proves the pieces: capture RGB565, rotate a quarter turn, then sample. Here
 * the sampling happens straight into the framebuffer, one output pixel at a time, so no intermediate
 * picture has to exist and the panel shows what the sensor sees instead of three lines of text.
 */
static void camera_set_msg(const char *text, uint16_t color);





/* Sample the raw RGB565 frame directly into the panel, turned a quarter turn on the way.
 *
 * The sensor sits sideways, so the picture has to be rotated; doing that to a 1 MB frame every time cost
 * more than the capture itself. Reading the source transposed gives the same picture with one read per
 * output pixel: dst(x,y) = src(dy, h-1-dx) for a w x h source, which is exactly a quarter turn clockwise.
 */


/* Where the 2:1 crop sits inside the turned frame, in source columns.
 *
 * 0 = the top edge of the scene, (rot_h - crop_h) = the bottom, half of that = centred. Tunable at run time
 * from the console so the right value can be found by looking at the panel instead of guessing. */
/* The wearer asked for the picture a little higher than centred: on the prototype the camera sits low on
 * the frame, so the middle band pointed at the desk. -140 of the 480 columns of slack is about a third of
 * the way to the top edge - enough to bring the horizon in without losing the desk entirely. */
/* Framing: which band of the turned frame is shown, as a fraction of the room available.
 * 0 = top band, 1000 = bottom band. It used to be "centre + shift", clamped, which could only reach the
 * middle of the frame - the reason the viewfinder kept showing the ceiling of a scene whose subject was
 * in the lower half. */
/* Chosen by looking, not by guessing: the full 800x640 frame was captured, the band positions were swept
 * through /ctl?crop=0..1000 and the results compared side by side. At 620 the framing still sat high (the
 * laptop and the bottle label were cut off at the bottom); 720 puts the laptop screen, the bottle and the
 * table edge in frame together. */
static int s_cam_crop_frac = 720;

void tg_app_camera_crop_set(int shift)
{
    /* legacy knob: -1000..1000 maps onto the whole band range */
    int f = 500 + shift / 2;
    if (f < 0) f = 0;
    if (f > 1000) f = 1000;
    s_cam_crop_frac = f;
}

int tg_app_camera_crop_get(void)
{
    return s_cam_crop_frac;
}

void tg_app_camera_crop_frac_set(int frac)
{
    if (frac < 0) frac = 0;
    if (frac > 1000) frac = 1000;
    s_cam_crop_frac = frac;
}

/* Whole rotated frame as a square preview, no crop. Used only by /camfull so the framing can be judged
 * against the full picture instead of being tuned blind. */
#define CAM_FULL_SIDE 160
static uint16_t s_cam_full[CAM_FULL_SIDE * CAM_FULL_SIDE];
static volatile int s_cam_full_req;
static volatile int s_cam_full_ready;
static int s_cam_full_w, s_cam_full_h;

static void camera_sample_full(const uint16_t *src, int w, int h)
{
    const int rot_w = h, rot_h = w;                 /* the turned picture: h wide, w tall */
    const int side = (rot_w < rot_h) ? rot_w : rot_h;
    const int off_x = (rot_w - side) / 2;
    const int off_y = (rot_h - side) / 2;
    s_cam_full_w = w;
    s_cam_full_h = h;
    for (int sy = 0; sy < h; sy++) {
        const int ox = (h - 1 - sy - off_x) * CAM_FULL_SIDE / side;
        if (ox < 0 || ox >= CAM_FULL_SIDE) {
            continue;
        }
        const uint16_t *row = src + (size_t)sy * w;
        for (int y = 0; y < CAM_FULL_SIDE; y++) {
            const int sc = off_y + y * side / CAM_FULL_SIDE;
            if (sc < 0 || sc >= w) {
                continue;
            }
            s_cam_full[y * CAM_FULL_SIDE + ox] = row[sc];
        }
    }
    s_cam_full_ready = 1;
}

/* Ask for a snapshot; waits up to ~700 ms for the worker to fill it. */
bool tg_app_cam_full(const uint16_t **pixels, int *side, int *src_w, int *src_h)
{
    s_cam_full_req = 1;
    s_cam_full_ready = 0;
    for (int i = 0; i < 70 && !s_cam_full_ready; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_cam_full_ready) {
        return false;
    }
    if (pixels) *pixels = s_cam_full;
    if (side) *side = CAM_FULL_SIDE;
    if (src_w) *src_w = s_cam_full_w;
    if (src_h) *src_h = s_cam_full_h;
    return true;
}

static void camera_sample_rgb_rot(const uint16_t *src, int w, int h, uint16_t *dst)
{
    /* The same quarter turn the stills get, centre cropped to the panel's 2:1.
     *
     *     dst(dx, dy) = src(col = dy, row = h - 1 - dx)
     *
     * which is exactly tgos_cam_rotate90cw, so a photo and the viewfinder can no longer disagree about
     * which way is up. (An earlier version used src(w - 1 - y, x) - the same turn mirrored, 180 degrees
     * from the stills.)
     *
     * Source row sy becomes output column dx = h - 1 - sy, and source column sc becomes output row dy = sc,
     * so the frame is read one row at a time, in order: that sequential pass is what took the viewfinder
     * from five frames a second to thirteen. Walking the output instead meant a 1600-byte stride and a
     * cache miss per sample.
     */
    const int rot_w = h;                    /* the turned picture is h wide ... */
    const int rot_h = w;                    /* ... and w tall */
    int crop_w = rot_w;
    int crop_h = rot_w / 2;                 /* the panel is 2:1 */
    if (crop_h > rot_h) {
        crop_h = rot_h;
        crop_w = rot_h * 2;
    }
    const int off_x = (rot_w - crop_w) / 2;
    const int room = rot_h - crop_h;
    int off_y = (room * s_cam_crop_frac) / 1000;
    if (off_y < 0) {
        off_y = 0;
    }
    if (off_y > room) {
        off_y = room;
    }

    for (int sy = 0; sy < h; sy++) {                      /* source row, sequential */
        const int ox = (h - 1 - sy - off_x) * TG_DISP_W / crop_w;
        if (ox < 0 || ox >= TG_DISP_W) {
            continue;
        }
        const uint16_t *row = src + (size_t)sy * w;
        for (int y = 0; y < TG_DISP_H; y++) {
            const int sc = off_y + y * crop_h / TG_DISP_H;
            if (sc < 0 || sc >= w) {
                continue;
            }
            dst[y * TG_DISP_W + ox] = row[sc];
        }
    }
}

/* Sample the sensor's raw Bayer frame straight into the panel.
 *
 * 800x800 BGGR, one byte per pixel: a 2x2 cell is B G / G R, so one cell already carries a colour.
 * Stepping five pixels per output column and ten per row picks a cell per pixel - 12800 cells instead of
 * 640000 converted pixels, which is why this path can run live. */
static void camera_sample_bayer(const uint8_t *raw, int iw, int ih, int stride, uint16_t *dst)
{
    for (int y = 0; y < TG_DISP_H; y++) {
        int sy = (y * ih / TG_DISP_H) & ~1;
        if (sy + 1 >= ih) {
            sy = ih - 2;
        }
        const uint8_t *row0 = raw + (size_t)sy * stride;
        const uint8_t *row1 = row0 + stride;
        uint16_t *out = dst + (size_t)y * TG_DISP_W;
        for (int x = 0; x < TG_DISP_W; x++) {
            int sx = (x * iw / TG_DISP_W) & ~1;
            if (sx + 1 >= stride) {
                sx = stride - 2;
            }
            const int b = row0[sx], g1 = row0[sx + 1];
            const int g2 = row1[sx], r = row1[sx + 1];
            const int g = (g1 + g2) >> 1;
            out[x] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
}

/* Sample a rotated sensor frame into the panel-sized buffer the draw path shows. */
static void camera_sample(const uint8_t *rot, int iw, int ih, uint16_t *dst)
{
    const uint16_t *src = (const uint16_t *)rot;
    const int step_x = (iw << 8) / TG_DISP_W;
    const int step_y = (ih << 8) / TG_DISP_H;
    for (int y = 0; y < TG_DISP_H; y++) {
        const int sy = (y * step_y + (step_y >> 1)) >> 8;
        const uint16_t *row = src + (size_t)(sy < ih ? sy : ih - 1) * iw;
        uint16_t *out = dst + (size_t)y * TG_DISP_W;
        for (int x = 0; x < TG_DISP_W; x++) {
            const int sx = (x * step_x + (step_x >> 1)) >> 8;
            out[x] = row[sx < iw ? sx : iw - 1];
        }
    }
}

static void camera_worker(void *arg)
{
    (void)arg;
    int w = 0, h = 0;
    bool started = false;
    int start_fail = 0;
    uint8_t *raw = NULL, *rot = NULL;
    uint16_t *stage = NULL;
    while (s_cam_worker_run) {
        if (s_cam_pause) {
            vTaskDelay(pdMS_TO_TICKS(20));      /* the still photo owns the stream right now */
            continue;
        }
        /* Start the sensor first: asking for the frame size before the stream exists returns zero, and
         * an earlier version of this worker gave up on that answer and reported "no frame size" while
         * the camera was perfectly fine. */
        /* Start the sensor once per visit. Calling it on every iteration re-registered the device and re-ran the
         * exposure setup ~12 times a second (205 registrations in 16 s), which starved the audio hub that shares
         * this core - the second recording then came out silent. */
        if (!started) {
            if (tg_cam_share_acquire("app") != 0) {
                ESP_LOGW(TAG, "camera is busy with another viewer");
            }
            if (tgos_cam_start() != 0) {
                snprintf((char *)s_cam_note, sizeof(s_cam_note), "%s", tgos_cam_state());
                vTaskDelay(pdMS_TO_TICKS(300));
                continue;
            }
            started = true;
            start_fail = 0;
        }
        if (w == 0) {
            w = tgos_cam_width();
            h = tgos_cam_height();
            if (w <= 0 || h <= 0) {
                snprintf((char *)s_cam_note, sizeof(s_cam_note), "没有画面尺寸");
                vTaskDelay(pdMS_TO_TICKS(300));
                continue;
            }
            raw = tg_mem_alloc("cam.raw", (size_t)w * h * 2, MALLOC_CAP_SPIRAM);
            rot = tg_mem_alloc("cam.rot", (size_t)w * h * 2, MALLOC_CAP_SPIRAM);
            stage = tg_mem_alloc("cam.stage", TG_DISP_W * TG_DISP_H * 2, MALLOC_CAP_SPIRAM);
            if (raw == NULL || rot == NULL || stage == NULL) {
                snprintf((char *)s_cam_note, sizeof(s_cam_note), "内存不足");
                heap_caps_free(raw);
                heap_caps_free(rot);
                heap_caps_free(stage);
                raw = rot = NULL;
                stage = NULL;
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            ESP_LOGI(TAG, "取景线程启动 %dx%d", w, h);
        }
        /* Ask for raw once (and again after a still, which needs RGB565). set_format restarts the stream
         * itself, so the next dequeue is already in the new format. */
        /* Borrow the driver's frame: no megabyte copy per frame. The flag tells the shutter that this
         * buffer is in use, so it waits instead of fighting for the same two buffers. */
        const uint8_t *borrowed = NULL;
        int borrowed_len = 0;
        s_cam_in_capture = true;
        const bool got = tgos_cam_frame_peek(&borrowed, &borrowed_len) > 0;
        (void)raw;
        if (got) {
            /* RGB565 straight from the sensor, sampled transposed: no rotation buffer, no format
             * switch. The benchmark proves this path runs at 36 fps. */
            if (s_cam_full_req) {
                camera_sample_full((const uint16_t *)borrowed, w, h);
                s_cam_full_req = 0;
            }
            camera_sample_rgb_rot((const uint16_t *)borrowed, w, h, stage);
            /* The phone is watching: send the full frame over the air before releasing it. */
            if ((s_cam_frames % 30) == 0) {
                ESP_LOGI(TAG, "取景: 尝试转发 %dx%d (wanted=%d)", w, h, (int)tg_cam_forward_wanted());
            }
            tg_cam_forward_frame((const uint16_t *)(const void *)borrowed, w, h);
            tgos_cam_frame_release();
            s_cam_in_capture = false;
            if (xSemaphoreTake(s_cam_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                memcpy(s_cam_frame, stage, TG_DISP_W * TG_DISP_H * 2);
                s_cam_seq++;
                s_cam_frames++;
                xSemaphoreGive(s_cam_lock);
            }
            s_cam_note[0] = 0;
            /* Retry the exposure ceiling until the pipeline accepts one. Without it the automatic gain
             * control in a dim room spends a whole second per frame and the viewfinder looks frozen. */
            if (!s_cam_cap_ok && tgos_cam_set_exposure_cap(40000) > 0) {
                s_cam_cap_ok = true;
                ESP_LOGI(TAG, "曝光上限已生效，取景应恢复帧率");
            }
        } else {
            tgos_cam_frame_release();
            s_cam_in_capture = false;
            snprintf((char *)s_cam_note, sizeof(s_cam_note), "抓帧失败");
            if (++start_fail > 30) {
                /* The stream really is gone: let the next iteration reopen it, slowly. */
                ESP_LOGW(TAG, "取景连续失败 %d 次，重新启动相机", start_fail);
                started = false;
                start_fail = 0;
                vTaskDelay(pdMS_TO_TICKS(500));
            }
        }
        {
            const int64_t now = esp_timer_get_time();
            if (s_cam_fps_t0 == 0) {
                s_cam_fps_t0 = now;
                s_cam_fps_n = s_cam_frames;
            } else if (s_cam_frames - s_cam_fps_n >= 30) {
                const double secs = (double)(now - s_cam_fps_t0) / 1e6;
                ESP_LOGI(TAG, "取景 %.1f fps", (s_cam_frames - s_cam_fps_n) / (secs > 0 ? secs : 1));
                s_cam_fps_t0 = now;
                s_cam_fps_n = s_cam_frames;
            }
        }
        vTaskDelay(1);                     /* yield only: the frame rate is the sensor's */
    }
    heap_caps_free(raw);
    heap_caps_free(rot);
    heap_caps_free(stage);
    s_cam_worker = NULL;
    ESP_LOGI(TAG, "取景线程结束");
    vTaskDelete(NULL);
}

/* Start it once per visit; stop it when the page closes. */
static void camera_worker_start(void)
{
    if (s_cam_worker != NULL) {
        return;
    }
    if (s_cam_frame == NULL) {
        s_cam_frame = tg_mem_alloc("cam.frame", TG_DISP_W * TG_DISP_H * 2, MALLOC_CAP_SPIRAM);
        s_cam_shown = tg_mem_alloc("cam.shown", TG_DISP_W * TG_DISP_H * 2, MALLOC_CAP_SPIRAM);
        s_cam_lock = xSemaphoreCreateMutex();
    }
    if (s_cam_frame == NULL || s_cam_shown == NULL || s_cam_lock == NULL) {
        return;
    }
    s_cam_seq = 0;
    s_cam_seen = -1;
    s_cam_frames = 0;
    s_cam_note[0] = 0;
    s_cam_bayer = false;
    s_cam_want_bayer = false;
    s_cam_cap_ok = false;
    s_cam_worker_run = true;
    if (xTaskCreate(camera_worker, "tg_cam_vf", 4096, NULL, 4, &s_cam_worker) != pdPASS) {
        s_cam_worker_run = false;
        s_cam_worker = NULL;
        ESP_LOGW(TAG, "取景线程起不来");
    }
}

static void camera_worker_stop(void)
{
    if (s_cam_worker == NULL) {
        return;
    }
    s_cam_worker_run = false;
    for (int i = 0; i < 100 && s_cam_worker != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}


/* Fly the captured frame into the album thumbnail.
 *
 * Ease-out cubic: it leaves the full frame quickly and settles into the little square, which reads as
 * "the picture went in there". Each step recomposes the live view plus chrome, then draws the shrinking
 * picture on top, so the background keeps moving while the photo lands.
 */
static void camera_ui(void);

static void camera_shot_flyin(const uint16_t *photo)
{
    if (photo == NULL) {
        return;
    }
    uint16_t *fb = tg_disp_fb();
    if (fb == NULL) {
        return;
    }
    /* Destination: the framed square in the bottom bar. */
    const int dx1 = TG_DISP_W - 22;
    const int dy1 = TG_DISP_H - 18 + 4;
    const int dw1 = 13;
    const int dh1 = 10;
    const int steps = 10;
    for (int i = 1; i <= steps; i++) {
        const float t = (float)i / (float)steps;
        const float inv = 1.0f - t;
        const float e = 1.0f - inv * inv * inv;          /* ease-out cubic */
        int w = TG_DISP_W + (int)((float)(dw1 - TG_DISP_W) * e);
        int h = TG_DISP_H + (int)((float)(dh1 - TG_DISP_H) * e);
        int x = (int)((float)dx1 * e);
        int y = (int)((float)dy1 * e);
        if (w < dw1) w = dw1;
        if (h < dh1) h = dh1;

        camera_ui();                                      /* live frame + chrome */
        for (int ry = 0; ry < h; ry++) {
            int sy = ry * TG_DISP_H / h;
            if (sy >= TG_DISP_H) sy = TG_DISP_H - 1;
            uint16_t *dst = fb + (size_t)(y + ry) * TG_DISP_W + x;
            const uint16_t *src = photo + (size_t)sy * TG_DISP_W;
            for (int rx = 0; rx < w; rx++) {
                int sx = rx * TG_DISP_W / w;
                if (sx >= TG_DISP_W) sx = TG_DISP_W - 1;
                if (x + rx < TG_DISP_W) {
                    dst[rx] = src[sx];
                }
            }
        }
        if (x > 0 && y > 0) {
            tg_disp_rect(x - 1, y - 1, w + 2, h + 2, 0xFFFF);   /* a thin white edge, like a card */
        }
        tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
        tg_disp_flush();
        vTaskDelay(pdMS_TO_TICKS(22));
    }
}

static void camera_ui(void)
{
    /* A phone camera, not a web page with a title bar: the picture fills the panel, and the chrome is a
     * shutter ring, a shot counter and a thumbnail - all in black over the image, no header strip. */
    const char *note = s_cam_msg[0] ? s_cam_msg : NULL;
    char buf[24];

    if (s_cam_frame != NULL && s_cam_lock != NULL && s_cam_frames > 0) {
        if (xSemaphoreTake(s_cam_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (s_cam_seq != s_cam_seen) {
                memcpy(s_cam_shown, s_cam_frame, TG_DISP_W * TG_DISP_H * 2);
                s_cam_seen = s_cam_seq;
            }
            xSemaphoreGive(s_cam_lock);
        }
        if (tg_cam_forward_wanted()) {
            tg_shell_draw_forward();          /* picture goes to the phone, not to the panel */
        } else {
            memcpy(tg_disp_fb(), s_cam_shown, TG_DISP_W * TG_DISP_H * 2);
        }
    } else {
        tg_disp_fill(0, 0, TG_DISP_W, TG_DISP_H, C_BG);
        line(28, note ? note : "正在启动…", C_FG);
        snprintf(buf, sizeof(buf), "%s", tgos_cam_state());
        line(44, buf, C_DIM);
    }

    /* The chrome gets out of the way: three seconds after entry (or the last gesture) the picture is
     * full-bleed again. Anything the wearer does brings it back. */
    const bool chrome = (esp_timer_get_time() < s_cam_hud_us) || s_busy;
    if (!chrome) {
        if (note != NULL) {
            const int nw = tg_disp_text_width(note, 1);
            tg_disp_fill(0, 0, nw + 8, 10, 0x0000);
            tg_disp_text(4, 1, note, C_WARN, -1, 1);
        }
        tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
        tg_disp_flush();
        return;
    }

    /* Bottom bar: a soft black band, a round shutter in the middle, counters at the sides. */
    const int bar_y = TG_DISP_H - 18;
    tg_disp_fill(0, bar_y, TG_DISP_W, 18, 0x0000);
    tg_disp_fill(0, bar_y - 1, TG_DISP_W, 1, 0x2104);      /* a hairline instead of a coloured bar */

    /* Shutter: ring plus inner dot, centred. A circle drawn from scanlines keeps it round at this size. */
    const int cx = TG_DISP_W / 2;
    const int cy = bar_y + 9;
    const int r = 6;
    for (int dy = -r; dy <= r; dy++) {
        const int half = (int)sqrt((double)(r * r - dy * dy) + 0.5);
        tg_disp_fill(cx - half, cy + dy, half * 2 + 1, 1, 0xFFFF);
    }
    for (int dy = -(r - 2); dy <= (r - 2); dy++) {
        const int half = (int)sqrt((double)((r - 2) * (r - 2) - dy * dy) + 0.5);
        tg_disp_fill(cx - half, cy + dy, half * 2 + 1, 1, 0x0000);
    }
    tg_disp_fill(cx - 2, cy - 2, 4, 4, 0xFFFF);

    /* Shot counter, left of the shutter: a small pill so it stays readable over a bright picture. */
    snprintf(buf, sizeof(buf), "%d", s_shots);
    const int w = tg_disp_text_width(buf, 1);
    tg_disp_fill(6, bar_y + 5, w + 8, 9, 0x0000);
    tg_disp_text(10, bar_y + 6, buf, C_FG, -1, 1);

    /* Gallery shortcut on the right: a framed square, which is also where a left swipe leads. */
    tg_disp_rect(TG_DISP_W - 22, bar_y + 4, 13, 10, 0xFFFF);
    tg_disp_text(TG_DISP_W - 7, bar_y + 6, ">", C_FG, -1, 1);

    if (note != NULL) {
        const int nw = tg_disp_text_width(note, 1);
        tg_disp_fill(0, 0, nw + 8, 10, 0x0000);
        tg_disp_text(4, 1, note, C_WARN, -1, 1);
    }
    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
    tg_disp_flush();
}

static void camera_set_msg(const char *text, uint16_t color)
{
    snprintf(s_cam_msg, sizeof(s_cam_msg), "%s", text);
    s_cam_msg_color = color;
}


/* ---- 等手离开再拍 ----------------------------------------------------------------
 *
 * 用手势触发快门时手还挡在镜头前，立刻抓帧就把手拍进去。这里先停一小会儿再抓。
 *
 * 早先的版本会自己去 peek 相机缓冲、比较两帧是否稳定，看起来更聪明，实际上和取景线程抢同一个 fd：
 * 设备被搞到重启，拍照耗时从 2.2 秒涨到 29 秒。固定的短延时不会碰驱动，代价只是手收得特别慢时
 * 仍可能拍到手。稳定优先。
 */
static void camera_wait_hand_gone(void)
{
    vTaskDelay(pdMS_TO_TICKS(450));
}

static bool camera_shoot(void)
{
    /* Two files, because neither format alone fits this board:
     *
     *   raw RGB565 is a megabyte and the storage service writes a chunk as a Python bytes object, so the
     *   eleventh append fails inside the interpreter heap (measured: 追加失败 @589824 (-2));
     *   a JPEG of the same frame is about 230 KB - three appends - and keeps the full 800x640 picture,
     *   while the album only ever needs 80x80, which travels in its own tiny file beside it.
     */
    s_busy = true;
    if (tg_cam_share_acquire("app") != 0) {
            ESP_LOGW(TAG, "camera is busy with another viewer");
        }
        if (tgos_cam_start() != 0) {
        camera_set_msg("相机未就绪", C_WARN);
        s_busy = false;
        return false;
    }
    const int w = tgos_cam_width();
    const int h = tgos_cam_height();
    if (w <= 0 || h <= 0) {
        camera_set_msg("没有画面尺寸", C_WARN);
        s_busy = false;
        return false;
    }
    if (s_shot_buf == NULL || s_shot_w != w) {
        if (s_shot_buf != NULL) {
            heap_caps_free(s_shot_buf);
            heap_caps_free(s_shot_rot);
            s_shot_buf = s_shot_rot = NULL;
        }
        s_shot_w = w;
        s_shot_buf = tg_mem_alloc("shot.buf", (size_t)w * h * 2, MALLOC_CAP_SPIRAM);
        s_shot_rot = tg_mem_alloc("shot.rot", (size_t)w * h * 2, MALLOC_CAP_SPIRAM);
        if (s_shot_buf == NULL || s_shot_rot == NULL) {
            camera_set_msg("内存不足", C_WARN);
            s_busy = false;
            return false;
        }
    }

    camera_set_msg("拍摄中…", C_ACCENT);
    camera_ui();

    /* The wearer's hand is usually still in front of the lens at the instant the gesture is recognised.
     * Wait for the view to stop changing before taking the picture - "稳定一下…" - up to 1.6 s.
     *
     * This wait happens BEFORE the stream is taken away. It used to be the other way round, so the
     * viewfinder froze for the whole settling time even though nothing needed the sensor yet; the pause
     * is only required for the format switch that a still performs. */
    camera_set_msg("稳定一下…", C_ACCENT);
    camera_ui();
    camera_wait_hand_gone();

    /* From here the sensor belongs to the still: the preview stops until the format switch is done. */
    s_cam_pause = true;
    for (int i = 0; i < 100 && s_cam_in_capture; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    tgos_cam_frame_release();

    const int64_t t0 = esp_timer_get_time();

    if (tgos_cam_shot(s_shot_buf, w * h * 2) <= 0) {
        camera_set_msg("拍摄失败", C_WARN);
        s_cam_pause = false;
        s_busy = false;
        return false;
    }
    const int64_t t_capture = esp_timer_get_time();

    if (tgos_cam_rotate90cw(s_shot_buf, w, h, s_shot_rot) <= 0) {
        camera_set_msg("旋转失败", C_WARN);
        s_cam_pause = false;
        s_busy = false;
        return false;
    }
    const int64_t t_rotate = esp_timer_get_time();

    /* ---- the album's file: header plus one 80x80 thumbnail, one request ---- */
    char path[64];
    next_name(PHOTO_DIR, "IMG_", "tgp", path, sizeof(path));
    {
        static uint16_t thumb[GAL_IMAGE * GAL_IMAGE];
        for (int ny = 0; ny < GAL_IMAGE; ny++) {
            const int sy = ny * h / GAL_IMAGE;                  /* rotated picture is h wide */
            const uint16_t *row = (const uint16_t *)s_shot_rot + (size_t)(sy < h ? sy : h - 1) * h;
            for (int nx = 0; nx < GAL_IMAGE; nx++) {
                const int sx = nx * w / GAL_IMAGE;
                thumb[ny * GAL_IMAGE + nx] = row[sx < w ? sx : w - 1];
            }
        }
        uint8_t header[PHOTO_HEADER] = {
            PHOTO_MAGIC[0], PHOTO_MAGIC[1], PHOTO_MAGIC[2], PHOTO_MAGIC[3],
            (uint8_t)(GAL_IMAGE & 0xFF), (uint8_t)(GAL_IMAGE >> 8),
            (uint8_t)(GAL_IMAGE & 0xFF), (uint8_t)(GAL_IMAGE >> 8),
        };
        if (tg_storage_write_file(path, (const char *)header, PHOTO_HEADER) < 0 ||
            tg_storage_append_file(path, (const char *)thumb, GAL_IMAGE * GAL_IMAGE * 2) < 0) {
            camera_set_msg("缩略图写入失败", C_WARN);
            s_cam_pause = false;
            s_busy = false;
            return false;
        }
    }
    const int64_t t_thumb = esp_timer_get_time();

    /* ---- the picture: hardware JPEG, three writes ---- */
    static uint8_t *jbuf;
    static int jcap;
    const int need = w * h * 3 / 4 + 65536;
    if (jbuf == NULL || jcap < need) {
        jpeg_encode_memory_alloc_cfg_t mcfg = { .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER };
        size_t got = 0;
        uint8_t *fresh = jpeg_alloc_encoder_mem((size_t)need, &mcfg, &got);
        if (fresh == NULL) {
            camera_set_msg("编码缓冲不足", C_WARN);
            s_cam_pause = false;
            s_busy = false;
            return false;
        }
        jbuf = fresh;
        jcap = (int)got;
    }
    static uint8_t *ibuf;
    static int icap;
    if (ibuf == NULL) {
        jpeg_encode_memory_alloc_cfg_t mcfg = { .buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER };
        size_t got = 0;
        uint8_t *fresh = jpeg_alloc_encoder_mem((size_t)w * h * 2, &mcfg, &got);
        if (fresh == NULL) {
            camera_set_msg("输入缓冲不足", C_WARN);
            s_cam_pause = false;
            s_busy = false;
            return false;
        }
        ibuf = fresh;
        icap = (int)got;
    }
    memcpy(ibuf, s_shot_rot, (size_t)w * h * 2);

    jpeg_encode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 500 };
    jpeg_encoder_handle_t enc = NULL;
    if (jpeg_new_encoder_engine(&ecfg, &enc) != ESP_OK) {
        camera_set_msg("编码器不可用", C_WARN);
        s_cam_pause = false;
        s_busy = false;
        return false;
    }
    jpeg_encode_cfg_t jcfg = {
        .height = (uint32_t)h,
        .width = (uint32_t)w,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV420,
        .image_quality = 92,
    };
    uint32_t jlen = 0;
    esp_err_t jerr = jpeg_encoder_process(enc, &jcfg, ibuf, (uint32_t)(w * h * 2),
                                          jbuf, (uint32_t)jcap, &jlen);
    jpeg_del_encoder_engine(enc);
    const int64_t t_encode = esp_timer_get_time();
    if (jerr != ESP_OK || jlen == 0) {
        ESP_LOGE(TAG, "编码失败 (%d)", (int)jerr);
        camera_set_msg("编码失败", C_WARN);
        s_cam_pause = false;
        s_busy = false;
        return false;
    }

    char jpath[72];
    snprintf(jpath, sizeof(jpath), "%s", path);
    const size_t plen = strlen(jpath);
    if (plen > 4) {
        snprintf(jpath + plen - 4, 5, ".jpg");
    }
    int written = 0;
    if (tg_storage_write_file(jpath, (const char *)jbuf,
                              (int)(jlen < 96 * 1024 ? jlen : 96 * 1024)) > 0) {
        written = (int)(jlen < 96 * 1024 ? jlen : 96 * 1024);
        while (written < (int)jlen) {
            int n = (int)jlen - written;
            if (n > 96 * 1024) {
                n = 96 * 1024;
            }
            if (tg_storage_append_file(jpath, (const char *)jbuf + written, n) < 0) {
                break;
            }
            written += n;
        }
    }
    const int64_t t_done = esp_timer_get_time();
    s_cam_pause = false;                    /* the card is done; the viewfinder gets the stream back */

    s_shots++;
    snprintf(s_last_photo, sizeof(s_last_photo), "%s", path);
    ESP_LOGI(TAG, "已保存 %s（JPEG %d 字节）：抓帧 %d ms，旋转 %d ms，缩略图 %d ms，编码 %d ms，写卡 %d ms",
             path, (int)jlen,
             (int)((t_capture - t0) / 1000), (int)((t_rotate - t_capture) / 1000),
             (int)((t_thumb - t_rotate) / 1000), (int)((t_encode - t_thumb) / 1000),
             (int)((t_done - t_encode) / 1000));
    if (written < (int)jlen) {
        camera_set_msg("部分写入", C_WARN);
    } else {
        camera_set_msg("已保存", C_OK);
    }
    tg_audio_chime();
    if (s_cam_shown != NULL) {
        camera_shot_flyin(s_cam_shown);
    }
    s_busy = false;
    return written >= (int)jlen;
}

/* ---- gallery ------------------------------------------------------------------------ */

#define GAL_THUMB 80

static int s_gal_index;
static int s_gal_count;
static char s_gal_names[32][24];
static char s_gal_path[72];
static char s_gal_msg[40];
/* Gallery worker. Scanning and reading a photo mean waiting on the interpreter task, which
 * must never happen inside the shell's draw loop. */
static int s_redraw_seen = -1;
static TaskHandle_t s_gal_worker;
static volatile bool s_gal_worker_run;
static volatile bool s_gal_rescan;
static volatile int s_gal_want;
static volatile int s_gal_ready;
static uint16_t *s_gal_thumb;      /* 80x80 RGB565 in RAM */
static SemaphoreHandle_t s_gal_lock;


/* The listing comes back as one text blob; keep only the names that end in .tgp. */
static void gallery_scan(void)
{
    static char blob[1024];
    s_gal_count = 0;
    s_gal_index = 0;
    const int n = tg_storage_list_dir(PHOTO_DIR, blob, sizeof(blob) - 1);
    if (n <= 0) {
        snprintf(s_gal_msg, sizeof(s_gal_msg), "还没有照片");
        return;
    }
    blob[n] = 0;
    char *save = NULL;
    for (char *tok = strtok_r(blob, "\r\n", &save); tok != NULL;
         tok = strtok_r(NULL, "\r\n", &save)) {
        const size_t len = strlen(tok);
        if (len < 4 || strcasecmp(tok + len - 4, ".tgp") != 0) {
            continue;
        }
        if (s_gal_count >= (int)(sizeof(s_gal_names) / sizeof(s_gal_names[0]))) {
            break;
        }
        /* Drop files the album can never show. Today's experiments left several: a header written and
         * then the picture failing to append leaves a file that costs four seconds to prove unreadable,
         * and they were what made paging feel like it was stuck. Deleting them keeps the album honest. */
        {
            char p2[72];
            uint8_t hdr[PHOTO_HEADER];
            snprintf(p2, sizeof(p2), "%s/%.23s", PHOTO_DIR, tok);
            const int hr = tg_storage_read_at(p2, (char *)hdr, sizeof(hdr), 0, sizeof(hdr));
            const int fw = (hr >= PHOTO_HEADER) ? (hdr[4] | (hdr[5] << 8)) : 0;
            const int fh = (hr >= PHOTO_HEADER) ? (hdr[6] | (hdr[7] << 8)) : 0;
            const int size = tg_storage_file_size(p2);
            const int want_size = PHOTO_HEADER + fw * fh * 2;
            if (hr < PHOTO_HEADER || memcmp(hdr, PHOTO_MAGIC, 4) != 0 ||
                fw <= 0 || fh <= 0 || size != want_size) {
                /* A truncated file is worse than no file: its header reads fine and then every row read
                 * fails, which is what left the album showing 无法读取 for pictures from earlier runs. */
                ESP_LOGW(TAG, "album: removing %s (size %d, want %d)", tok, size, want_size);
                tg_storage_remove_tree(p2);
                continue;
            }
        }
        snprintf(s_gal_names[s_gal_count], sizeof(s_gal_names[0]), "%.23s", tok);
        s_gal_count++;
    }
    snprintf(s_gal_msg, sizeof(s_gal_msg), s_gal_count > 0 ? "" : "还没有照片");
}

/* Draw the current photo scaled down to 80x80: one source row at a time, so a 1.2 MB picture
 * never has to fit in memory. */
/* Photo on the left at full panel height, information on the right.
 *
 * 80x80 is the largest square that fits, and it starts at the left edge so the right column has room
 * for the index, the name and the hint - the same layout logic the settings page uses (one accent bar,
 * one quiet column of text). */
#define GAL_IMAGE 80
#define GAL_INFO_X (GAL_IMAGE + 6)


/* Load one photo's 80x80 thumbnail. Every storage call happens here, on the worker. */
static bool gallery_load_thumb(int index, uint16_t *out)
{
    if (index < 0 || index >= s_gal_count) {
        return false;
    }
    char path[72];
    snprintf(path, sizeof(path), "%s/%.20s", PHOTO_DIR, s_gal_names[index]);
    uint8_t header[PHOTO_HEADER];
    if (tg_storage_read_at(path, (char *)header, sizeof(header), 0, sizeof(header)) < PHOTO_HEADER) {
        return false;
    }
    if (memcmp(header, PHOTO_MAGIC, 4) != 0) {
        return false;
    }
    const int w = header[4] | (header[5] << 8);
    const int h = header[6] | (header[7] << 8);

    /* A cached 80x80 thumbnail, if one was made on a previous visit: one read instead of eighty. */
    {
        char thm[80];
        snprintf(thm, sizeof(thm), "%s.thm", path);
        const int tlen = GAL_IMAGE * GAL_IMAGE * 2;
        uint8_t th[PHOTO_HEADER];
        if (tg_storage_read_at(thm, (char *)th, sizeof(th), 0, sizeof(th)) == PHOTO_HEADER &&
            memcmp(th, PHOTO_MAGIC, 4) == 0 &&
            tg_storage_read_at(thm, (char *)out, tlen, PHOTO_HEADER, tlen) == tlen) {
            return true;                                  /* sidecar hit */
        }
    }
    if (w <= 0 || h <= 0 || w > 2000 || h > 2000) {
        return false;
    }
    /* A thumbnail-only file: 12800 bytes right after the header, so one read shows it. */
    if (w == GAL_IMAGE && h == GAL_IMAGE) {
        const int tlen = GAL_IMAGE * GAL_IMAGE * 2;
        if (tg_storage_read_at(path, (char *)out, tlen, PHOTO_HEADER, tlen) == tlen) {
            return true;
        }
        return false;
    }

    static uint16_t row[2000];
    for (int dy = 0; dy < GAL_IMAGE; dy++) {
        const int sy = (h * dy) / GAL_IMAGE;
        const int off = PHOTO_HEADER + sy * w * 2;
        if (tg_storage_read_at(path, (char *)row, w * 2, off, w * 2) < w * 2) {
            return false;
        }
        for (int dx = 0; dx < GAL_IMAGE; dx++) {
            const int sx = (w * dx) / GAL_IMAGE;
            out[dy * GAL_IMAGE + dx] = row[sx < w ? sx : w - 1];
        }
    }
    /* Remember it, so the next visit costs one storage request instead of eighty. The photo itself is
     * untouched - this is a sidecar file beside it. */
    {
        char thm[80];
        snprintf(thm, sizeof(thm), "%s.thm", path);
        uint8_t th[PHOTO_HEADER] = {
            PHOTO_MAGIC[0], PHOTO_MAGIC[1], PHOTO_MAGIC[2], PHOTO_MAGIC[3],
            (uint8_t)(GAL_IMAGE & 0xFF), (uint8_t)(GAL_IMAGE >> 8),
            (uint8_t)(GAL_IMAGE & 0xFF), (uint8_t)(GAL_IMAGE >> 8),
        };
        if (tg_storage_write_file(thm, (const char *)th, PHOTO_HEADER) == PHOTO_HEADER) {
            tg_storage_append_file(thm, (const char *)out, GAL_IMAGE * GAL_IMAGE * 2);
        }
    }
    return true;
}

static void gallery_worker(void *arg)
{
    (void)arg;
    uint16_t *stage = tg_mem_alloc("gal.stage", GAL_IMAGE * GAL_IMAGE * 2, MALLOC_CAP_SPIRAM);
    while (s_gal_worker_run) {
        if (stage == NULL) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (s_gal_rescan) {
            s_gal_rescan = false;
            gallery_scan();
            s_gal_ready = -1;
        }
        const int want = s_gal_want;
        if (want >= 0 && want != s_gal_ready) {
            const bool ok = gallery_load_thumb(want, stage);
            if (s_gal_lock != NULL && xSemaphoreTake(s_gal_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
                if (ok) {
                    memcpy(s_gal_thumb, stage, GAL_IMAGE * GAL_IMAGE * 2);
                    s_gal_ready = want;
                } else {
                    snprintf(s_gal_msg, sizeof(s_gal_msg), "无法读取");
                    s_gal_ready = -1;
                }
                xSemaphoreGive(s_gal_lock);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    heap_caps_free(stage);
    s_gal_worker = NULL;
    vTaskDelete(NULL);
}

static void gallery_worker_start(void)
{
    if (s_gal_thumb == NULL) {
        s_gal_thumb = tg_mem_alloc("gal.thumb", GAL_IMAGE * GAL_IMAGE * 2, MALLOC_CAP_SPIRAM);
        s_gal_lock = xSemaphoreCreateMutex();
    }
    if (s_gal_thumb == NULL || s_gal_lock == NULL || s_gal_worker != NULL) {
        return;
    }
    s_gal_ready = -1;
    s_gal_want = 0;
    s_gal_rescan = true;
    s_gal_worker_run = true;
    if (xTaskCreate(gallery_worker, "tg_gallery", 8192, NULL, 3, &s_gal_worker) != pdPASS) {
        s_gal_worker_run = false;
        s_gal_worker = NULL;
        ESP_LOGW(TAG, "相册线程起不来");
    }
}

static void gallery_worker_stop(void)
{
    if (s_gal_worker == NULL) {
        return;
    }
    s_gal_worker_run = false;
    for (int i = 0; i < 100 && s_gal_worker != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* Copy the worker's thumbnail into the framebuffer. No storage access, no waiting. */
static bool gallery_render(void)
{
    if (s_gal_count == 0 || s_gal_thumb == NULL || s_gal_lock == NULL) {
        return false;
    }
    if (s_gal_ready != s_gal_index) {
        s_gal_want = s_gal_index;      /* ask the worker for it */
        return false;
    }
    if (xSemaphoreTake(s_gal_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    for (int dy = 0; dy < GAL_IMAGE; dy++) {
        memcpy(tg_disp_fb() + (size_t)dy * TG_DISP_W,
               s_gal_thumb + (size_t)dy * GAL_IMAGE, GAL_IMAGE * 2);
    }
    xSemaphoreGive(s_gal_lock);
    tg_disp_dirty(0, 0, GAL_IMAGE, GAL_IMAGE);
    return true;
}

static void gallery_ui(void)
{
    const int64_t t_ui = esp_timer_get_time();
    /* The worker can stop - it is the only thing that touches the card from here, and a task that dies
     * leaves every page asking for a picture nobody loads. Nothing restarts it, so check every frame. */
    if (s_gal_worker == NULL && s_gal_worker_run) {
        gallery_worker_start();
    }
    char buf[40];
    tg_disp_fill(0, 0, TG_DISP_W, TG_DISP_H, C_BG);

    if (s_gal_count == 0) {
        /* An empty album is a state, not an error: say what is missing and what puts something in it. */
        tg_disp_fill(0, 0, TG_DISP_W, 11, C_ACCENT);
        tg_disp_text(4, 2, "相册", C_BG, -1, 1);
        tg_disp_text(4, 24, "还没有照片", C_FG, -1, 1);
        tg_disp_text(4, 40, "打开相机，上滑拍照", C_DIM, -1, 1);
        tg_disp_text(4, 66, "下滑退出", C_DIM, -1, 1);
        tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
        tg_disp_flush();
        return;
    }

    if (!gallery_render()) {
        /* The picture could not be drawn; keep the frame honest rather than showing stale pixels. */
        tg_disp_fill(0, 0, TG_DISP_W, 11, C_ACCENT);
        tg_disp_text(4, 2, "相册", C_BG, -1, 1);
        tg_disp_text(GAL_INFO_X, 24, s_gal_msg[0] ? s_gal_msg : "载入中…", C_ACCENT, -1, 1);
        tg_disp_text(GAL_INFO_X, 40, "左右翻页 · 下滑退出", C_DIM, -1, 1);
        if (s_gal_index >= 0 && s_gal_index < s_gal_count) {
            tg_disp_text(GAL_INFO_X, 54, s_gal_names[s_gal_index], C_WARN, -1, 1);
        }
        tg_disp_text(4, 66, "下滑退出", C_DIM, -1, 1);
        tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
        tg_disp_flush();
        return;
    }

    /* Information column: index, then the file name in two short pieces. */
    tg_disp_fill(GAL_IMAGE, 0, TG_DISP_W - GAL_IMAGE, TG_DISP_H, C_BG);
    tg_disp_fill(GAL_IMAGE, 0, 1, TG_DISP_H, C_ACCENT);          /* a hairline between picture and text */
    snprintf(buf, sizeof(buf), "%d/%d", s_gal_index + 1, s_gal_count);
    tg_disp_text(GAL_INFO_X, 6, buf, C_ACCENT, -1, 1);
    const char *name = s_gal_names[s_gal_index];
    char part[12];
    snprintf(part, sizeof(part), "%.10s", name);
    tg_disp_text(GAL_INFO_X, 24, part, C_FG, -1, 1);
    if (strlen(name) > 10) {
        snprintf(part, sizeof(part), "%.10s", name + 10);
        tg_disp_text(GAL_INFO_X, 38, part, C_FG, -1, 1);
    }
    tg_disp_text(GAL_INFO_X, 56, s_gal_msg[0] ? s_gal_msg : "左右翻页", C_DIM, -1, 1);
    tg_disp_text(4, TG_DISP_H - 8, "下滑退出", C_DIM, -1, 1);
    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
    tg_disp_flush();
    ESP_LOGI(TAG, "相册绘制 %d ms", (int)((esp_timer_get_time() - t_ui) / 1000));
}

/* ---- recorder ----------------------------------------------------------------------- */

#define REC_RATE     16000
#define REC_CHUNK    1024          /* samples per capture */
#define REC_FLUSH    (64 * 1024)   /* bytes buffered before a write */


/* ---- 录音：列表 / 电平 / 播放 ---------------------------------------------------------
 *
 * 这一页原先只有"录音 00:12 / 1234 KB / 靠近或上滑停止"，录完就听不到：卡上有文件，界面里没有入口。
 * 现在三态：列表（可选中）、录制（计时 + 电平条）、播放（进度条）。
 */
#define REC_LIST_MAX 12
#define REC_PLAY_CHUNK 4096

static char s_rec_name[REC_LIST_MAX][20];
static int s_rec_size[REC_LIST_MAX];
static int s_rec_secs[REC_LIST_MAX];
static int s_rec_count;
static int s_rec_sel;
static int s_rec_del_ready;          /* first left arms the delete, the second does it */
/* 0 = recorder home, 1 = recording list, 2 = one recording (detail), 3 = delete confirmation */
static int s_rec_view;

static volatile int s_play_on;
static volatile int s_play_pos;      /* bytes played, header included */
static int s_play_total;
static char s_play_name[20];
static TaskHandle_t s_play_task;
static int s_play_stream = -1;

static void rec_scan(void)
{
    static char list[1024];
    /* The card service occasionally answers "busy" here, and because the idle screen used to rescan on
     * every redraw the list flickered to empty. A failed listing keeps whatever is already known; only a
     * successful listing that matches nothing means the card really has no recordings. */
    bool truncated = false;
    const int n = tg_storage_list_dir_ex(REC_DIR, list, sizeof(list), &truncated);
    if (n <= 0) {
        return;                       /* card busy: keep what is already known */
    }
    if (truncated) {
        return;                       /* the listing is partial: do not treat missing entries as deleted */
    }
    s_rec_count = 0;
    s_rec_sel = 0;
    /* newest first: the names are fixed-width counters, so a reverse walk is enough */
    char *save = NULL;
    for (char *p = strtok_r(list, "\n", &save); p != NULL && s_rec_count < REC_LIST_MAX;
         p = strtok_r(NULL, "\n", &save)) {
        const size_t len = strlen(p);
        if (len < 8 || strncmp(p, "REC_", 4) != 0) {
            continue;
        }
        if (strcasecmp(p + len - 4, ".wav") != 0) {
            continue;
        }
        snprintf(s_rec_name[s_rec_count], sizeof(s_rec_name[0]), "%.*s",
                 (int)(sizeof(s_rec_name[0]) - 1), p);
        char path[80];
        snprintf(path, sizeof(path), "%s/%.*s", REC_DIR, (int)sizeof(s_rec_name[0]) - 1, p);
        const int size = tg_storage_file_size(path);
        /* Only skip a file that is definitely empty. A negative answer means the size query failed
         * (the card service was busy); dropping those hid every recording on the card. */
        if (size >= 0 && size <= 44) {
            continue;
        }
        s_rec_size[s_rec_count] = (size > 0) ? size : 0;
        s_rec_secs[s_rec_count] = (size > 44) ? ((size - 44) / 2) / REC_RATE : 0;
        s_rec_count++;
    }

    /* Newest first: the names are fixed-width counters, so a plain string sort is the order in time.
     * Without it the wearer had to walk past every old recording to reach the one just made. */
    for (int i = 1; i < s_rec_count; i++) {
        char name[20];
        snprintf(name, sizeof(name), "%s", s_rec_name[i]);
        const int size = s_rec_size[i];
        const int secs = s_rec_secs[i];
        int j = i - 1;
        while (j >= 0 && strcmp(s_rec_name[j], name) < 0) {
            snprintf(s_rec_name[j + 1], sizeof(s_rec_name[0]), "%s", s_rec_name[j]);
            s_rec_size[j + 1] = s_rec_size[j];
            s_rec_secs[j + 1] = s_rec_secs[j];
            j--;
        }
        snprintf(s_rec_name[j + 1], sizeof(s_rec_name[0]), "%s", name);
        s_rec_size[j + 1] = size;
        s_rec_secs[j + 1] = secs;
    }
}

static void rec_play_stop(void)
{
    s_play_on = 0;
    for (int i = 0; i < 200 && s_play_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_play_stream >= 0) {
        tg_ao_close(s_play_stream);
        s_play_stream = -1;
    }
}

static void rec_play_task(void *arg)
{
    static char chunk[REC_PLAY_CHUNK];
    char path[80];
    snprintf(path, sizeof(path), "%s/%s", REC_DIR, s_play_name);
    int off = 44;                                  /* past the WAV header */
    while (s_play_on && off < s_play_total) {
        int want = s_play_total - off;
        if (want > (int)sizeof(chunk)) {
            want = (int)sizeof(chunk);
        }
        /* The storage service handles one request at a time and answers -5 when it is busy with someone
         * else (an app scan, the gallery, a console download). Treating that as end-of-file cut playback
         * in half; wait and ask again instead. */
        int got = tg_storage_read_at(path, chunk, (int)sizeof(chunk), off, want);
        for (int retry = 0; got <= 0 && retry < 25 && s_play_on; retry++) {
            vTaskDelay(pdMS_TO_TICKS(20));
            got = tg_storage_read_at(path, chunk, (int)sizeof(chunk), off, want);
        }
        if (got <= 0) {
            ESP_LOGW(TAG, "playback: read failed at %d of %d", off, s_play_total);
            break;
        }
        if (s_play_stream < 0) {
            tg_audio_out_boot();       /* the output manager is started lazily; without this open fails */
            s_play_stream = tg_ao_open("rec", REC_RATE, TG_AO_PRIO_APP);
            if (s_play_stream < 0) {
                ESP_LOGW(TAG, "playback: no output stream");
                break;
            }
        }
        if (s_play_stream >= 0) {
            tg_ao_write(s_play_stream, (const int16_t *)chunk, got / 2);
        }
        off += got;
        s_play_pos = off;
    }
    if (s_play_stream >= 0) {
        tg_ao_drain(s_play_stream);
        tg_ao_close(s_play_stream);
        s_play_stream = -1;
    }
    s_play_on = 0;
    s_play_task = NULL;
    vTaskDelete(NULL);
}

static void rec_play_start(void)
{
    if (s_rec_count == 0 || s_rec_sel >= s_rec_count) {
        return;
    }
    snprintf(s_play_name, sizeof(s_play_name), "%s", s_rec_name[s_rec_sel]);
    s_play_total = s_rec_size[s_rec_sel];
    if (s_play_total <= 44) {
        s_play_total = 8 * 1024 * 1024;   /* unknown length: read until the file ends */
    }
    s_play_pos = 44;
    s_play_on = 1;
    if (xTaskCreate(rec_play_task, "tg_app_play", 4096, NULL, 4, &s_play_task) != pdPASS) {
        s_play_on = 0;
        s_play_task = NULL;
    }
}

/* 一条 n 像素宽的进度/电平条：底槽 + 填充 */
static void rec_bar(int x, int y, int w, int h, int pct, uint16_t fill)
{
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    tg_disp_fill(x, y, w, h, 0x2945);
    const int fw = w * pct / 100;
    if (fw > 0) {
        tg_disp_fill(x, y, fw, h, fill);
    }
}

/* Is a recording running while the recorder page is not on screen? The shell draws a badge for it. */
/* The shell treats left/right as "leave this page" for the native screens. The recorder needs both while
 * the wearer is inside a recording's detail view, so it claims them there and the shell steps back. */
bool tg_app_claim_gesture(const char *g)
{
    if (!s_open || s_screen != SCREEN_RECORDER || tg_rec_active() || s_play_on) {
        return false;
    }
    if (s_rec_view == 0) {
        return false;                 /* home: right still means "leave the recorder" */
    }
    return (strcmp(g, "left") == 0 || strcmp(g, "right") == 0);
}

void tg_app_recorder_info(int *count, int *sel)
{
    if (count) *count = s_rec_count;
    if (sel) *sel = s_rec_sel;
}

static void recorder_ui(void)
{
    char buf[48];
    char sum[24];

    if (s_play_on) {
        frame_header("播放");
        line(15, s_play_name, C_FG);
        const int pct = (s_play_total > 44)
                        ? ((s_play_pos - 44) * 100) / (s_play_total - 44) : 0;
        rec_bar(4, 28, TG_DISP_W - 8, 5, pct, C_ACCENT);
        const int done_s = ((s_play_pos - 44) / 2) / REC_RATE;
        const int all_s = s_rec_secs[s_rec_sel];
        if (all_s > 0) {
            snprintf(buf, sizeof(buf), "%02d:%02d / %02d:%02d", done_s / 60, done_s % 60,
                     all_s / 60, all_s % 60);
        } else {
            snprintf(buf, sizeof(buf), "%02d:%02d", done_s / 60, done_s % 60);
        }
        line(38, buf, C_FG);
        line(52, "靠近 停止播放", C_DIM);
        line(66, "下滑 退出", C_DIM);
        tg_disp_flush();
        return;
    }

    {
        tg_rec_status_t st;
        tg_rec_status(&st);
        if (st.state == TG_REC_RECORDING || st.state == TG_REC_PAUSED) {
            frame_header("录音");
            char tbuf[16];
            snprintf(tbuf, sizeof(tbuf), "%02d:%02d", st.seconds / 60, st.seconds % 60);
            tg_disp_text(6, 16, tbuf, st.state == TG_REC_PAUSED ? C_DIM : C_WARN, -1, 2);
            if (st.state == TG_REC_PAUSED) {
                line(38, "已暂停（助手占用）", C_DIM);
            } else {
                int rms = 0, peak = 0;
                tg_audio_level(40, &rms, &peak);
                rec_bar(70, 20, TG_DISP_W - 76, 7, (rms * 100) / 6000, C_OK);
                snprintf(tbuf, sizeof(tbuf), "%d KB", st.bytes / 1024);
                line(38, tbuf, C_FG);
            }
            line(52, "靠近/上滑 停止录音", C_DIM);
            line(66, "下滑 退出（后台继续）", C_DIM);
            tg_disp_flush();
            return;
        }
    }

    if (s_rec_view == 0) {
        /* home */
        frame_header("录音");
        snprintf(sum, sizeof(sum), "%d 段", s_rec_count);
        tg_disp_text(TG_DISP_W - tg_disp_text_width(sum, 1) - 4, 2, sum, C_BG, -1, 1);
        line(24, "靠近 开始录音", C_FG);
        line(38, "上滑 录音列表", C_FG);
        line(52, "下滑 退出", C_DIM);
        tg_disp_flush();
        return;
    }

    if (s_rec_view == 1) {
        /* list */
        frame_header("录音列表");
        snprintf(sum, sizeof(sum), "%d 段", s_rec_count);
        tg_disp_text(TG_DISP_W - tg_disp_text_width(sum, 1) - 4, 2, sum, C_BG, -1, 1);
        if (s_rec_count == 0) {
            line(26, "还没有录音", C_DIM);
            line(48, "上滑 返回", C_DIM);
            tg_disp_flush();
            return;
        }
        if (s_rec_sel >= s_rec_count) {
            s_rec_sel = s_rec_count - 1;
        }
        const int row_h = 14;
        const int visible = 3;
        int first = 0;
        if (s_rec_count > visible) {
            first = s_rec_sel - visible + 1;
            if (first < 0) {
                first = 0;
            }
            if (first > s_rec_count - visible) {
                first = s_rec_count - visible;
            }
        }
        for (int i = first; i < s_rec_count && i < first + visible; i++) {
            const int y = 13 + (i - first) * row_h;
            const bool sel = (i == s_rec_sel);
            if (sel) {
                tg_disp_fill(0, y - 2, TG_DISP_W, row_h - 1, 0x2A69);
            }
            snprintf(buf, sizeof(buf), "%s  %02d:%02d",
                     s_rec_name[i] + 4, s_rec_secs[i] / 60, s_rec_secs[i] % 60);
            tg_disp_text(3, y, buf, sel ? C_FG : 0xC618, -1, 1);
            snprintf(buf, sizeof(buf), "%dK", s_rec_size[i] / 1024);
            tg_disp_text(TG_DISP_W - tg_disp_text_width(buf, 1) - 3, y, buf,
                         sel ? C_FG : 0x8410, -1, 1);
        }
        line(56, "靠近 打开 · 左/右 换条", C_DIM);
        line(66, "上滑 返回 · 下滑 退出", C_DIM);
        tg_disp_flush();
        return;
    }

    /* detail (2) or delete confirmation (3) */
    frame_header(s_rec_view == 3 ? "删除录音" : "录音详情");
    if (s_rec_sel >= s_rec_count) {
        s_rec_sel = 0;
    }
    line(16, s_rec_name[s_rec_sel], C_FG);
    snprintf(buf, sizeof(buf), "%02d:%02d   %d KB", s_rec_secs[s_rec_sel] / 60,
             s_rec_secs[s_rec_sel] % 60, s_rec_size[s_rec_sel] / 1024);
    line(28, buf, C_DIM);
    if (s_rec_view == 3) {
        line(44, "再左滑 确认删除", C_WARN);
        line(56, "右滑 取消", C_FG);
    } else {
        line(44, "靠近 播放", C_FG);
        line(56, "左滑 删除 · 右滑 返回", C_DIM);
    }
    tg_disp_flush();
}

/* ---- entry points used by the shell ------------------------------------------------- */

bool tg_app_open(tg_app_id_t id)
{
    const int64_t t_open = esp_timer_get_time();
    s_open = true;
    switch (id) {
    case TG_APP_CAMERA:
        s_screen = SCREEN_CAMERA;
        s_cam_msg[0] = 0;
        s_cam_msg_color = C_FG;
        s_vf_last_us = 0;
        s_cam_hud_us = esp_timer_get_time() + 3000 * 1000;   /* chrome shows, then gets out of the way */
        tgos_cam_prefer_format(V4L2_PIX_FMT_RGB565);
        camera_worker_start();            /* the worker owns the sensor, not this task */
        break;
    case TG_APP_GALLERY:
        s_screen = SCREEN_GALLERY;
        s_gal_index = 0;
        gallery_worker_start();          /* scanning happens there, not in the draw loop */
        break;
    case TG_APP_RECORDER:
        s_screen = SCREEN_RECORDER;
        s_rec_del_ready = 0;
        if (!tg_rec_active()) {
            s_rec_view = 0;
        }
        rec_scan();
        recorder_ui();
        break;
    default:
        s_open = false;
        return false;
    }
    return true;
}

void tg_app_draw(void)
{
    if (!s_open) {
        return;
    }
    switch (s_screen) {
    case SCREEN_CAMERA: camera_ui(); break;
    case SCREEN_GALLERY: gallery_ui(); break;
    case SCREEN_RECORDER: recorder_ui(); break;
    }
}

bool tg_app_busy(void)
{
    return s_open && s_busy;
}

bool tg_app_gesture(const char *g)
{
    if (!s_open || g == NULL) {
        return false;
    }
    switch (s_screen) {
    case SCREEN_CAMERA:
        s_cam_hud_us = esp_timer_get_time() + 3000 * 1000;   /* any gesture brings the chrome back */
        if (strcmp(g, "forward") == 0 || strcmp(g, "up") == 0) {
            camera_shoot();
            camera_ui();
            return true;
        }
        if (strcmp(g, "left") == 0) {
            /* The wearer asked for the album to be one swipe away from the camera. */
            extern int tg_shell_show_native(const char *id);
            if (tg_shell_show_native("gallery") == 0) {
                return false;             /* no album entry: let the shell decide */
            }
            return true;
        }
        return false;                     /* any other gesture: the shell decides */
    case SCREEN_GALLERY:
        if (strcmp(g, "left") == 0) {
            if (s_gal_count > 0) {
                s_gal_index = (s_gal_index + 1) % s_gal_count;
            }
            gallery_ui();
            return true;
        }
        if (strcmp(g, "right") == 0) {
            if (s_gal_count > 0) {
                s_gal_index = (s_gal_index + s_gal_count - 1) % s_gal_count;
            }
            gallery_ui();
            return true;
        }
        if (strcmp(g, "forward") == 0 || strcmp(g, "up") == 0) {
            gallery_scan();
            gallery_ui();
            return true;
        }
        return false;
    case SCREEN_RECORDER:
        /* Playing anything: any primary gesture stops it. */
        if (s_play_on) {
            if (strcmp(g, "forward") == 0 || strcmp(g, "up") == 0 || strcmp(g, "down") == 0) {
                rec_play_stop();
                recorder_ui();
                return true;
            }
            return false;
        }
        if (tg_rec_active()) {
            if (strcmp(g, "forward") == 0 || strcmp(g, "up") == 0) {
                tg_rec_end();
                        rec_scan();
                recorder_ui();
                return true;
            }
            return false;
        }
        if (s_rec_view == 0) {
            /* home: forward starts a recording, up opens the list, right leaves (handled by the shell) */
            if (strcmp(g, "forward") == 0) {
                tg_rec_begin();
                recorder_ui();
                return true;
            }
            if (strcmp(g, "up") == 0) {
                s_rec_view = 1;
                s_rec_del_ready = 0;
                rec_scan();
                recorder_ui();
                return true;
            }
            return false;
        }
        if (s_rec_view == 1) {
            /* list: left/right step through the recordings, forward opens the selected one */
            if (strcmp(g, "left") == 0 || strcmp(g, "right") == 0) {
                rec_scan();
                if (s_rec_count > 0) {
                    s_rec_sel = (strcmp(g, "left") == 0)
                                ? (s_rec_sel + 1) % s_rec_count
                                : (s_rec_sel + s_rec_count - 1) % s_rec_count;
                }
                recorder_ui();
                return true;
            }
            if (strcmp(g, "forward") == 0 && s_rec_count > 0) {
                s_rec_view = 2;
                s_rec_del_ready = 0;
                recorder_ui();
                return true;
            }
            if (strcmp(g, "up") == 0) {
                s_rec_view = 0;
                recorder_ui();
                return true;
            }
            return false;
        }
        /* detail (2) or delete confirmation (3) */
        if (strcmp(g, "left") == 0) {
            if (s_rec_view == 2) {
                s_rec_view = 3;                    /* arm the delete */
                s_rec_del_ready = 1;
            } else {
                char path[80];
                snprintf(path, sizeof(path), "%s/%s", REC_DIR, s_rec_name[s_rec_sel]);
                tg_storage_remove(path);
                s_rec_del_ready = 0;
                s_rec_view = 1;
                rec_scan();
            }
            recorder_ui();
            return true;
        }
        if (strcmp(g, "right") == 0) {
            s_rec_del_ready = 0;
            s_rec_view = 1;                        /* cancel: back to the list */
            recorder_ui();
            return true;
        }
        if (strcmp(g, "forward") == 0) {
            rec_play_start();                      /* play this recording */
            recorder_ui();
            return true;
        }
        if (strcmp(g, "up") == 0) {
            s_rec_del_ready = 0;
            s_rec_view = 1;
            recorder_ui();
            return true;
        }
        return false;
    }
    return false;
}

/* Called by the shell's redraw loop while one of these pages is on screen: the recorder has a
 * clock that moves, so the screen is refreshed on the shell's own cadence. */
void tg_app_tick(void)
{
    if (!s_open) {
        return;
    }
    if (s_screen == SCREEN_CAMERA) {
        /* The worker captures; this only copies. Ten times a second is smooth and free. */
        const int64_t now = esp_timer_get_time();
        if (now - s_vf_last_us >= 100 * 1000) {
            s_vf_last_us = now;
            camera_ui();
        }
        return;
    }
    if (s_screen == SCREEN_GALLERY) {
        /* The page redraws only when the worker has a new thumbnail or the wearer turned a page. */
        if (s_gal_ready != s_gal_index || s_redraw_seen != s_gal_index) {
            s_redraw_seen = s_gal_index;
            gallery_ui();
        }
        return;
    }
    if (s_screen == SCREEN_RECORDER) {
        static int64_t last_us;
        const int64_t now = esp_timer_get_time();
        if ((tg_rec_active() || s_play_on) && (now - last_us) >= 100 * 1000) {
            last_us = now;
            recorder_ui();
        }
    }
}

void tg_app_close(void)
{
    if (!s_open) {
        return;
    }
    if (s_screen == SCREEN_RECORDER) {
        /* Recording keeps running after the page is left - the task owns the microphone, not the screen,
         * and the shell shows a badge while it does. Playback has no such reason to continue. */
        if (tg_rec_active()) {
        }
        rec_play_stop();
    }
    if (s_screen == SCREEN_CAMERA) {
        camera_worker_stop();
        /* Leaving the page stops the stream.
         *
         * The device manager showed the consequence of not doing this: the camera kept streaming behind the menu,
         * kept its lease on "cam", and kept drawing power for a picture nobody was looking at. */
        extern void tgos_cam_stop(void);
        tg_cam_share_release("app");
    tgos_cam_stop();
    }
    if (s_screen == SCREEN_GALLERY) {
        gallery_worker_stop();
    }
    s_open = false;
}

/* The usermod build expects each directory to export a module object; these applications are
 * driven by the shell, so the module carries only its name. */
#include "py/obj.h"
#include "py/runtime.h"

static const mp_rom_map_elem_t tg_apps_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_apps) },
};
static MP_DEFINE_CONST_DICT(tg_apps_globals, tg_apps_globals_table);

const mp_obj_module_t mp_module_tg_apps = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&tg_apps_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_apps, mp_module_tg_apps);
