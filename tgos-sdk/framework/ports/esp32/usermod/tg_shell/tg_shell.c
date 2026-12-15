/*
 * tg_shell - the TGOS system UI, written in C.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * Everything that is not a third-party app lives here: the boot hand-over, the
 * home screen with its app grid, the app menu, the settings page and the status
 * bar. It runs in its own FreeRTOS task and draws straight into the shared
 * framebuffer, so it keeps working even when the Python heap is busy or an app
 * is being torn down.
 *
 * Gestures (PAJ7620 through tg_input):
 *   left/right  move the selection horizontally
 *   up/down     move the selection vertically
 *   forward     open the selected item
 *   backward    go back one page
 */

#include <stdio.h>
#include <string.h>

#include "py/runtime.h"
#include "py/obj.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "tg_font5x7.h"
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h" /* xTaskCreatePinnedToCore (IDF >= 5.4) */

#include "tg_display.h"
#include "../tg_assistant/tg_assistant.h"
#include "../tg_kws/tg_kws.h"
#include "../tg_sr/tg_sr.h"
#include "../tg_storage/tg_storage.h"
void tg_disp_bind_owner(void);
#include "tg_input.h"
#include "../tg_audio/tg_audio.h"
#include "../tg_apps/tg_apps.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdlib.h>
#include <time.h>
#include <sys/time.h>
#include "tg_shell.h"
#include "tg_audio.h"

/* defined further down with the assistant state; the notification cue must not talk over it */


static volatile int s_ai_state;
/* Observability for the assistant: which tool ran last, how many calls have been made this session, and the last
 * reply text. Without these the tool loop is invisible from outside the device. */
static char s_ai_tool[32];
static char s_ai_reply[96];
static volatile int s_ai_calls;
static char s_pc_ask_id[24];
static int s_pc_ask_msg_id;
#include "esp_heap_caps.h"

/* defined below; used by the page transition before its definition */
static void render_page(void);
static uint16_t lerp565(uint16_t a, uint16_t b, int t, int max);

static const char *TAG = "tg_shell";

/* ------------------------------------------------------------------ theme */
#define C_BG 0x0000
#define C_BAR 0x0A10 /* status bar */
#define C_FG 0xFFFF
#define C_ACCENT 0x07E0
#define C_DIM 0x8410
#define C_SEL 0x07E0

#define BAR_H 11
#define AP_NAME "TGOS-Setup"
#define TICK_MS 20

typedef enum {
    PAGE_SPLASH = 0,
    PAGE_HOME,
    PAGE_MENU,
    PAGE_SETTINGS,
    PAGE_GUIDE,
    PAGE_APP,      /* a Python app owns the screen */
    PAGE_APPS,     /* the application manager */
    PAGE_ASSISTANT,/* the AI assistant */
    PAGE_CAMERA,   /* native: camera application */
    PAGE_GALLERY,  /* native: photo browser */
    PAGE_RECORDER, /* native: audio recorder */
    PAGE_NOTIFY,   /* native: notification centre, left swipe from the clock */
    PAGE_COUNT,
} tg_page_t;

/* ------------------------------------------------------------------ state */
static volatile bool s_running;
static TaskHandle_t s_task;
static volatile tg_page_t s_page = PAGE_HOME;
static volatile int s_sel;
static volatile bool s_redraw = true;

/* 绘制统计：每秒真正画了几帧、其中几帧是整屏。
 *
 * 只用来量，不参与任何决定。此前"界面抽搐"之类的问题无法验证，就是因为手上没有这个数字。 */
static volatile uint32_t s_frames_drawn;
static volatile uint32_t s_frames_full;
static int64_t s_fps_win_us;
static int s_fps_win_frames;
static volatile int s_fps10;
static volatile int s_wifi, s_bt, s_bat = -1;
static volatile int s_disp_ok = 1;
/* boot animation timing */
#define SPLASH_TOTAL_MS      5200
#define SPLASH_FADE_IN_MS    1300
#define SPLASH_LETTER_FADE   420
static const int k_letter_start[4] = { 900, 1450, 2000, 2550 };
static const char k_word[] = "TGOS";

static int16_t s_sin[256];
static bool s_sin_ready;

/* splash -> home transition: fade out, wallpaper up, widgets in */
#define SPLASH_OUT_MS 1200
static bool s_splash_out;
static int64_t s_splash_out_us;
static uint16_t *s_splash_wall;     /* wallpaper only */
static uint16_t *s_splash_home;     /* wallpaper + widgets */

static int64_t s_splash_us;
static char s_boot_target[16] = "home";

/* Apps published by the Python host: the menu shows one per page. */
#define MENU_MAX 64
static char s_app_id[MENU_MAX][24];
static char s_app_label[MENU_MAX][16];
static char s_app_ver[MENU_MAX][12];   /* from app.json, may be empty */
static volatile int s_app_count;

/* 应用图标：32x32 RGB565 + 1 位透明掩码，发布时一次读进 PSRAM。
 *
 * 16x16 在 160x80 的面板上比内建字形小一圈，而且没有透明 —— 贴在壁纸上是个黑方块。 */
#define TG_ICON_PX 32
#define TG_ICON_BYTES (TG_ICON_PX * TG_ICON_PX * 2)
#define TG_ICON_MASK ((TG_ICON_PX * TG_ICON_PX + 7) / 8)
static uint16_t *s_app_icon[MENU_MAX];
static uint8_t *s_app_icon_mask[MENU_MAX];
static volatile uint8_t s_app_icon_ok[MENU_MAX];
/* 诊断：成功读入的图标数量（0 说明读取方向有问题，>0 而不显示说明绘制方向有问题）。 */
static volatile int s_icons_loaded;
static volatile int s_icons_tried;
static char s_icon_id[MENU_MAX][24];   /* whose picture is cached at that index */
int tg_shell_icons_loaded(void) { return s_icons_loaded; }
int tg_shell_icons_tried(void) { return s_icons_tried; }

/* Every entry the menu can show, C or python, has a number and a kind. */
typedef struct {
    int id;             /* stable number, unique across both kinds */
    const char *name;   /* python module id, or the native page key */
    const char *label;
    bool native;        /* drawn by C */
    tg_page_t page;     /* for native entries */
} app_entry_t;

/* An empty publish dropped the menu from 4 entries to 2 for a moment; only
 * believe it if it stays empty. */
static int64_t s_apps_empty_us;
/* menu page transition: slide the outgoing icon out and the new one in */
#define MENU_ANIM_MS 320
/* how long a BACK is ignored after a forward (the hand withdrawing) */
#define FORWARD_BACK_GUARD_MS 300   /* measured: 500/1200 made confirm -> back feel dead; see PITFALLS 9 */
static volatile int s_menu_prev;
static volatile int s_menu_dir = 1;
static volatile int64_t s_menu_anim_us = -1000000;
static volatile int s_menu_hold = -1;   /* >=0: freeze progress for screenshots */
static volatile int64_t s_menu_hold_us;  /* when the freeze was requested */
/* the arrow hint runs on its own clock so it is independent of the slide */
#define ARROW_ANIM_MS 500
static volatile int64_t s_arrow_us = -1000000;
static volatile int s_status_wifi;  /* last value from boot */
static volatile int s_set_sel;      /* settings cursor */
static int64_t s_app_handover_us;   /* when an app was asked for */
/* Set the moment the shell decides to take the screen back, so the host stops
 * drawing immediately instead of fighting the exit animation. */
static volatile int s_app_wait_rounds;   /* handover grace rounds */
static volatile bool s_app_revoked;
static volatile int s_app_slot = -1;
/* Leaving a native page is armed, not timed.
 *
 * It starts disarmed, so the gesture that opened the page - or the hand withdrawing right after it - can
 * never close it. Any gesture that is not an exit arms it; from then on one exit gesture leaves. */
static bool s_native_armed;
static volatile int64_t s_app_enter_us;   /* ignore exits right after an entrance */   /* menu entry the app was opened from */
/* The launch request is held back until the zoom animation has finished: letting
 * the python host draw while the shell is still compositing made the two fight
 * over the panel. */
static char s_app_req_pending[24];
/* an application asked for from outside the shell (the console's ?app=), handled on the shell task */
static volatile bool s_ext_open_pending;
static char s_ext_open[24];
/* An application the assistant asked for, opened from the shell's own loop once no turn is
 * running. Opening it from the assistant's task raced the page state machine, and the app was
 * revoked again a moment later. */
static char s_app_later[24];
/* Index waiting to be opened through the menu's own path (see the loop below). */
static int s_open_next = -1;

/* ---- capsule toast, drawn by the shell itself ---------------------------- */
#define TOAST_MAX 40
#define TOAST_FADE_IN_MS  150
#define TOAST_FADE_OUT_MS 300
#define TOAST_ALPHA       200
static char s_toast_text[TOAST_MAX];
static volatile int64_t s_toast_start_us;
static volatile int64_t s_toast_until_us;
static int64_t s_back_armed_us;     /* first "away" waiting for confirmation */

static void toast_show(const char *text, int ms)
{
    snprintf(s_toast_text, sizeof(s_toast_text), "%s", text);
    const int64_t now = esp_timer_get_time();
    s_toast_start_us = now;
    s_toast_until_us = now + (int64_t)ms * 1000;
}

/* blend a horizontal run of the framebuffer towards colour */
static void blend_row(int x, int y, int w, uint16_t color, int alpha)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL || y < 0 || y >= TG_DISP_H) {
        return;
    }
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (x + w > TG_DISP_W) {
        w = TG_DISP_W - x;
    }
    for (int i = 0; i < w; i++) {
        fb[y * TG_DISP_W + x + i] = lerp565(fb[y * TG_DISP_W + x + i], color, alpha, 255);
    }
    tg_disp_dirty(x, y, w, 1);
}

/* current opacity of the toast, 0 when it is not showing */
static int toast_alpha(void)
{
    const int64_t now = esp_timer_get_time();
    if (s_toast_until_us == 0 || now >= s_toast_until_us) {
        return 0;
    }
    const int64_t held = s_toast_until_us - s_toast_start_us;
    const int64_t in = now - s_toast_start_us;
    const int64_t left = s_toast_until_us - now;
    int a = TOAST_ALPHA;
    if (in < TOAST_FADE_IN_MS * 1000) {
        a = (int)(TOAST_ALPHA * in / (TOAST_FADE_IN_MS * 1000));
    } else if (left < TOAST_FADE_OUT_MS * 1000) {
        a = (int)(TOAST_ALPHA * left / (TOAST_FADE_OUT_MS * 1000));
    }
    (void)held;
    return a;
}

/* a small translucent capsule with text, near the top of the screen */
/* the question dialog paints the running wallpaper as its background */
static void draw_wallpaper(void);

#define MODAL_LEN 96
static char s_modal_text[MODAL_LEN];
static volatile int s_modal_live;          /* >=0 while a question is on screen */
static volatile int s_modal_answer;        /* 0 none, 1 yes, 2 no */
static volatile int64_t s_modal_flash_us;  /* when the answer was given: drives the full-screen wash */
static volatile int s_modal_flash_side;    /* 0 none, 1 confirm side, 2 refuse side */
static volatile int s_modal_prev_page = -1;/* page to restore when the question closes */
static volatile int s_modal_kind;          /* 0 = yes/no (tick/cross), 1 = choice (A/B) */

static void glow_text(int x, int y, const char *text, uint16_t core)
{
    /* A cheap bloom: the same string in a dim colour walked around the centre, then the bright core on top. Eight
     * offsets is enough at this size and costs nothing but a few hundred pixels. */
    const uint16_t halo = 0x39E7;
    tg_disp_text(x - 1, y, text, halo, -1, 1);
    tg_disp_text(x + 1, y, text, halo, -1, 1);
    tg_disp_text(x, y - 1, text, halo, -1, 1);
    tg_disp_text(x, y + 1, text, halo, -1, 1);
    tg_disp_text(x - 1, y - 1, text, halo, -1, 1);
    tg_disp_text(x + 1, y + 1, text, halo, -1, 1);
    tg_disp_text(x, y, text, core, -1, 1);
}

/* tick: the check mark on the right, the cross on the left, drawn as strokes so they read at 160x80 */
static void pick_mark(int x, int y, bool tick, uint16_t col)
{
    if (tick) {
        for (int i = 0; i < 5; i++) {
            tg_disp_fill(x + i, y + 4 + i, 2, 2, col);
        }
        for (int i = 0; i < 9; i++) {
            tg_disp_fill(x + 5 + i, y + 8 - i, 2, 2, col);
        }
    } else {
        for (int i = 0; i < 10; i++) {
            tg_disp_fill(x + i, y + i, 2, 2, col);
            tg_disp_fill(x + 9 - i, y + i, 2, 2, col);
        }
    }
}

static void draw_modal(void)
{
    if (s_modal_live == 0) {
        return;
    }
    if (s_modal_flash_side != 0) {
        const int age = (int)((esp_timer_get_time() - s_modal_flash_us) / 1000);
        s_redraw = true;
        if (age >= 170) {
            s_modal_live = 0;
            s_modal_flash_side = 0;
            s_modal_flash_us = 0;
            /* The answer deliberately stays readable after the dialog closes: the poller samples it every 200 ms and
             * the closing wash is only 170 ms, so clearing here made it miss the gesture and send zero. It is cleared
             * when the next question is shown instead. */
            if (s_modal_prev_page >= 0) {
                s_page = (tg_page_t)s_modal_prev_page;
                s_modal_prev_page = -1;
            }
            s_redraw = true;
            return;
        }
        const int p = age * 1000 / 170;
        const int eased = p * (2000 - p) / 1000;
        const int w = TG_DISP_W * (1000 - eased) / 1000;
        if (w > 0) {
            const uint16_t tint = (s_modal_flash_side == 1) ? 0xEF7D : 0x630C;
            if (s_modal_flash_side == 1) {
                tg_disp_fill(TG_DISP_W - w, 0, w, TG_DISP_H, tint);
            } else {
                tg_disp_fill(0, 0, w, TG_DISP_H, tint);
            }
        }
        return;
    }

    /* Its own window: a clean dark surface with two soft glows framing the choose sides. No wallpaper and no
     * remnants of the page underneath, which is what "覆盖在其他 APP 上面" looked like before. */
    tg_disp_fill(0, 0, TG_DISP_W, TG_DISP_H, 0x0841);
    for (int y = 0; y < TG_DISP_H; y++) {
        const int dy = y - TG_DISP_H / 2;
        const int d = (dy < 0 ? -dy : dy);
        const int w = 16 - d / 5;
        if (w > 0) {
            tg_disp_fill(0, y, w, 1, 0x2104);                       /* left: refuse glow */
            tg_disp_fill(TG_DISP_W - w, y, w, 1, 0x2945);           /* right: confirm glow */
        }
    }
    if (s_modal_kind == 1) {
        /* a choice is just two branches: B on the left where the hand refuses, A on the right where it agrees */
        tg_disp_text(8, TG_DISP_H / 2 - 4, "B", 0xFFFF, -1, 2);
        tg_disp_text(TG_DISP_W - 18, TG_DISP_H / 2 - 4, "A", 0xFFFF, -1, 2);
    } else {
        pick_mark(4, TG_DISP_H / 2 - 5, false, 0x9CF3);
        pick_mark(TG_DISP_W - 15, TG_DISP_H / 2 - 5, true, 0xE71C);
    }

    /* question: at most nine characters per line so nothing runs off the panel */
    int y = 12;
    int used = 0;
    const char *t = s_modal_text;
    while (*t && used < 4) {
        char line[44];
        int n = 0, chars = 0;
        while (*t && chars < 9) {
            unsigned char c = (unsigned char)*t;
            int len = 1;
            if ((c & 0xE0) == 0xC0) len = 2;
            else if ((c & 0xF0) == 0xE0) len = 3;
            else if ((c & 0xF8) == 0xF0) len = 4;
            if (n + len >= (int)sizeof(line)) break;
            for (int k = 0; k < len && *t; k++) line[n++] = *t++;
            chars++;
        }
        line[n] = 0;
        tg_disp_text(22, y, line, 0xFFFF, -1, 1);
        y += 12;
        used++;
    }
    tg_disp_text(22, TG_DISP_H - 11, (s_modal_kind == 1) ? "左 B      右 A" : "左 拒绝   右 同意",
                 0x7BEF, -1, 1);
}


static void draw_toast(void)
{
    const int alpha = toast_alpha();
    if (alpha <= 0) {
        return;
    }
    const int tw = tg_disp_text_width(s_toast_text, 1);
    const int w = tw + 16;
    const int h = 18;
    int x = (TG_DISP_W - w) / 2;
    if (x < 2) {
        x = 2;
    }
    const int y = 24;

    for (int row = 0; row < h; row++) {
        int inset = 0;
        if (row < 3) {
            inset = 3 - row;
        } else if (row >= h - 3) {
            inset = 3 - (h - 1 - row);
        }
        blend_row(x + inset, y + row, w - 2 * inset, 0x18E3, alpha);
    }
    /* the glyphs fade too, by scaling their brightness with the capsule */
    const uint16_t fg = lerp565(0x0000, 0xFFFF, alpha * 255 / TOAST_ALPHA, 255);
    tg_disp_text(x + 8, y + (h - 12) / 2, s_toast_text, fg, -1, 1);
}
/* One hand approach produces FWD and then BACK as it withdraws; the BACK is the
 * tail of the same movement, so it must not undo what the FWD just did. */
static int64_t s_last_forward_us;
static int64_t s_last_dir_us;       /* last left/right/up/down, to mute strays */
/* one gesture that arrived while a transition owned the screen */
static char s_app_err[192];   /* last host/app exception, readable from /ctl */
static char s_pending_g[16];
static volatile bool s_pending_valid;

/* Repainting the whole wallpaper for every frame was slower than the transition
 * itself, which made the slide look frozen. The band holding label+icon is
 * cached right after the wallpaper is drawn and memcpy'd back per frame. */
/* ---- page transition (whole screen slides) ------------------------------ */
#define PAGE_ANIM_MS 220
static uint16_t *s_snap;        /* previous screen, captured on transition start */
static uint16_t *s_target;      /* freshly rendered destination screen        */
static volatile int64_t s_page_anim_us;
static volatile int s_page_anim_dir = 1;   /* +1: content moves up */
static volatile tg_page_t s_page_anim_to;
static volatile int s_page_anim_axis = 0;
static volatile bool s_force_wallpaper_only;    /* 0 vertical, 1 horizontal, 2 zoom */
static volatile int s_zoom_outward;          /* zoom: 1 grows, 0 shrinks */
static int s_zoom_from_snap;
static volatile bool s_page_anim_on;
static volatile int64_t s_anim_since_us;   /* when the current page animation started */
static int s_page_anim_prev_off;

/* Take the two full frame buffers once, at start, and never release them: taking
 * and freeing 25.6 KB blocks while animations run is how PSRAM gets fragmented,
 * and a lazily allocated buffer can fail right when a transition needs it. */
static void frame_buffers_reserve(void)
{
    if (s_snap == NULL) {
        s_snap = heap_caps_malloc(TG_DISP_W * TG_DISP_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    if (s_target == NULL) {
        s_target = heap_caps_malloc(TG_DISP_W * TG_DISP_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    if (s_snap == NULL || s_target == NULL) {
        ESP_LOGW(TAG, "frame buffers unavailable: transitions degrade to a cut");
    }
}

static bool page_anim_alloc(void)
{
    if (s_snap == NULL) {
        s_snap = heap_caps_malloc(TG_DISP_W * TG_DISP_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        s_target = heap_caps_malloc(TG_DISP_W * TG_DISP_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    return s_snap != NULL && s_target != NULL;
}

static void page_anim_begin_axis(tg_page_t to, int dir, int axis);

/* Remember what is on screen now; the animation slides from it to the new page. */

/* Finish a running page transition immediately.
 *
 * page_anim_begin() snapshots the framebuffer as the "from" image. If a transition is already playing,
 * that snapshot is a half-composed frame, and the next animation then slides from a picture that never
 * existed - which is the "strange upward slide" seen after leaving the assistant. Settling first costs
 * one frame and keeps the snapshot honest. */
void tg_shell_frame_stats(int *frames, int *full, int *fps10)
{
    if (frames != NULL) {
        *frames = (int)s_frames_drawn;
    }
    if (full != NULL) {
        *full = (int)s_frames_full;
    }
    if (fps10 != NULL) {
        *fps10 = (int)s_fps10;
    }
}

static void render(void);

static void page_anim_settle(void)
{
    if (!s_page_anim_on) {
        return;
    }
    /* Finish the transition instead of re-rendering the old page.
     *
     * page_anim_begin() has already rendered the destination into s_target; putting that on the panel is
     * exactly the state the animation would have ended in. Re-rendering the *current* page was wrong:
     * app_open() has moved the selection by this point, so the menu was redrawn on entry zero and the
     * wearer saw <1/10> flash past while opening the camera. */
    if (s_target != NULL) {
        memcpy((void *)tg_disp_fb(), s_target, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));
        tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
    if (s_modal_live) { draw_modal(); }   /* last layer: nothing may draw over a question */
        tg_disp_flush();
    }
    s_page = s_page_anim_to;
    s_page_anim_on = false;
    s_anim_since_us = 0;          /* cleared here, or the watchdog later believes a finished animation is stuck */
    s_redraw = true;
}

static void page_anim_begin(tg_page_t to, int dir)
{
    page_anim_settle();
    if (!page_anim_alloc()) {
        s_page = to;
        s_redraw = true;
        return;
    }
    const uint16_t *fb = tg_disp_fb();
    if (fb == NULL) {
        s_page = to;
        s_redraw = true;
        return;
    }
    memcpy(s_snap, fb, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));

    /* Render the destination once now: the animation frames only compose, which
     * is what keeps them cheap (drawing the wallpaper per frame cost more than
     * the whole transition). */
    const tg_page_t saved = s_page;
    s_page = to;
    render_page();
    s_page = saved;
    memcpy(s_target, fb, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));

    s_page_anim_to = to;
    s_page_anim_dir = dir;
    s_page_anim_axis = 0;
    s_page_anim_us = esp_timer_get_time();
    s_page_anim_prev_off = 0;
    s_page_anim_on = true; s_anim_since_us = esp_timer_get_time();
    /* The notification centre moves horizontally. The sign comes from the caller and is set at the two places that
     * enter and leave the page; forcing it here as well overrode those callers and, with the wrong combination, left
     * the page unable to open at all. */
    if (to == PAGE_NOTIFY || s_page == PAGE_NOTIFY) {
        s_page_anim_axis = 1;
    }
}

/* dir > 0 moves the content to the right, which is what "back" looks like */
static void page_anim_begin_axis(tg_page_t to, int dir, int axis)
{
    page_anim_begin(to, dir);
    s_page_anim_axis = axis;
}

/* Zoom: the snapshot is scaled around the centre over the freshly rendered
 * destination. outward grows it past the screen (entering), otherwise it shrinks
 * into the middle and reveals the destination (leaving). */
static void page_anim_begin_zoom(tg_page_t to, int outward)
{
    page_anim_settle();
    if (!page_anim_alloc()) {
        s_page = to;
        s_redraw = true;
        return;
    }
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        s_page = to;
        s_redraw = true;
        return;
    }
    memcpy(s_snap, fb, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));

    if (to == PAGE_APP) {
        /* the app has not drawn yet: black behind the growing frame */
        memset(s_target, 0, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));
    } else {
        const tg_page_t saved = s_page;
        s_page = to;
        render_page();
        s_page = saved;
        memcpy(s_target, fb, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));
    }

    s_page_anim_to = to;
    s_page_anim_axis = 2;
    s_zoom_outward = outward;
    s_zoom_from_snap = 1;
    s_page_anim_us = esp_timer_get_time();
    s_page_anim_prev_off = 0;
    s_page_anim_on = true; s_anim_since_us = esp_timer_get_time();
    /* The notification centre moves horizontally. The sign comes from the caller and is set at the two places that
     * enter and leave the page; forcing it here as well overrode those callers and, with the wrong combination, left
     * the page unable to open at all. */
    if (to == PAGE_NOTIFY || s_page == PAGE_NOTIFY) {
        s_page_anim_axis = 1;
    }
}

#define MENU_BAND_Y 6
#define MENU_BAND_H 74   /* includes the page indicator row */
static uint16_t *s_menu_bg;
static bool s_menu_bg_ok;

/* The menu's background cache needs a guaranteed wallpaper underneath it, and draw_wallpaper() is
 * defined far below: forward declare it, and keep the force flag next to its only user. */
static bool s_wall_force;

static void menu_bg_capture(void)
{
    if (s_menu_bg == NULL) {
        s_menu_bg = heap_caps_malloc(TG_DISP_W * MENU_BAND_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (s_menu_bg == NULL) {
            return;
        }
    }
    /* Repaint the band first, bypassing the wallpaper rate limit.
     *
     * The cache is meant to hold the wallpaper alone, so the slide can restore a clean strip and draw the
     * moving pair on top. It used to copy whatever was in the framebuffer - and when the wallpaper limiter
     * skipped a frame, that was the previous menu frame with its icon already on it. The old icon then came
     * back every time the wearer slid to the next entry. */
    s_wall_force = true;
    draw_wallpaper();
    s_wall_force = false;

    const uint16_t *fb = tg_disp_fb();
    if (fb == NULL) {
        return;
    }
    for (int y = 0; y < MENU_BAND_H; y++) {
        memcpy(&s_menu_bg[y * TG_DISP_W], &fb[(MENU_BAND_Y + y) * TG_DISP_W],
               TG_DISP_W * sizeof(uint16_t));
    }
    s_menu_bg_ok = true;
}

static void menu_bg_restore(void)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL || s_menu_bg == NULL || !s_menu_bg_ok) {
        return;
    }
    for (int y = 0; y < MENU_BAND_H; y++) {
        memcpy(&fb[(MENU_BAND_Y + y) * TG_DISP_W], &s_menu_bg[y * TG_DISP_W],
               TG_DISP_W * sizeof(uint16_t));
    }
    tg_disp_dirty(0, MENU_BAND_Y, TG_DISP_W, MENU_BAND_H);
}

/* Built-in entries come first, so the menu count is simply these plus whatever
 * the Python host published - the page indicator follows the real total. */
typedef struct {
    const char *id;
    const char *label;
} menu_builtin_t;

static const menu_builtin_t k_builtin[] = {
    {"assistant", "TG HELPER"},
    {"camera", "相机"},
    {"gallery", "相册"},
    {"recorder", "录音"},
    {"settings", "设置"},
};

#define MENU_BUILTIN ((int)(sizeof(k_builtin) / sizeof(k_builtin[0])))

static int menu_total(void)
{
    return MENU_BUILTIN + s_app_count;
}

static const char *menu_id(int i)
{
    if (i < MENU_BUILTIN) {
        return k_builtin[i].id;
    }
    const int py = i - MENU_BUILTIN;
    return (py < s_app_count) ? s_app_id[py] : "";
}

static const char *menu_label(int i)
{
    if (i < MENU_BUILTIN) {
        return k_builtin[i].label;
    }
    const int py = i - MENU_BUILTIN;
    return (py < s_app_count) ? s_app_label[py] : "";
}
static volatile int s_splash_hold;  /* set when splash is shown on request */
static volatile int s_clock_h, s_clock_m;
static bool s_sntp_started, s_time_valid;
/* No RTC battery here: the last known time is cached in NVS and the clock
 * resumes from it on boot until NTP corrects it. */
#define TIME_NVS_NS "tgtime"
static int64_t s_cached_epoch;
static int64_t s_cached_uptime_s;
static bool s_cached_valid;
static int64_t s_last_save_s;
static int s_cache_load_tries;   /* NVS may not be ready when the shell starts */

static void clock_update(void);
void tg_shell_mark_guide_done(void);

/* The boot guide runs exactly once: completion is stored in NVS, so the next
 * power-on goes straight to the home screen. */
#define GUI_NVS_NS "tggui"

/* NVS is not initialised by the shell itself; tg_portal does it, but the shell
 * reads its cached time much earlier. Initialise on first use (nvs_flash_init is
 * idempotent and reports ESP_ERR_INVALID_STATE when it is already up). */
static bool shell_nvs_ready(void)
{
    static bool ok;
    if (ok) {
        return true;
    }
    const esp_err_t err = nvs_flash_init();
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE || err == ESP_ERR_NVS_NO_FREE_PAGES) {
        ok = true;
    }
    return ok;
}

/* Remember how far the walkthrough got.
 *
 * A reboot used to restart it at step one even when five of six steps had been done, and the only moment
 * anything was stored was the very last step - so "I went through the guide" and "the guide is still there"
 * could both be true. */
static int guide_step_get(void)
{
    if (!shell_nvs_ready()) {
        return 0;
    }
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(GUI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    const esp_err_t err = nvs_get_u8(h, "guide_step", &v);
    nvs_close(h);
    return (err == ESP_OK) ? (int)v : 0;
}

static void guide_step_put(int step)
{
    if (!shell_nvs_ready()) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(GUI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "guide_step", (uint8_t)(step < 0 ? 0 : (step > 255 ? 255 : step)));
    nvs_commit(h);
    nvs_close(h);
}

static bool guide_done_get(void)
{
    if (!shell_nvs_ready()) {
        return false;
    }

    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(GUI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    const esp_err_t err = nvs_get_u8(h, "guide_done", &v);
    nvs_close(h);
    return (err == ESP_OK) && (v != 0);
}

static void guide_done_set(void)
{
    if (!shell_nvs_ready()) {
        return;
    }

    nvs_handle_t h;
    if (nvs_open(GUI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    const esp_err_t we = nvs_set_u8(h, "guide_done", 1);
    const esp_err_t ce = nvs_commit(h);
    nvs_close(h);
    if (we != ESP_OK || ce != ESP_OK) {
        /* Silence here is what hid the failure: the guide came back on every boot and nothing said why. */
        ESP_LOGE(TAG, "could not store guide_done (set=%d commit=%d)", (int)we, (int)ce);
    } else {
        ESP_LOGI(TAG, "boot guide marked as done");
    }
}
static volatile int s_gesture_count;
/* Debounce: the sensor repeats a gesture, and repeats right after an animation
 * would advance the menu again by itself. */
static char s_last_debounce[16];
static int64_t s_last_debounce_us;
static volatile int s_debug;      /* draw the gesture overlay */
/* Boot guide is a challenge: every step demands one gesture that has to be
 * recognised before the next step unlocks. */
static volatile int s_guide_step;
static bool s_guide_from_settings;   /* entered from settings, not at first boot */
static volatile int s_guide_fb;        /* 0 none, 1 passed, 2 retry */
static volatile int s_anim;            /* animation frame counter */

/* While a Python app owns the screen the shell stops drawing and queues the
 * gestures for it instead. */
#define APP_Q 8
static char s_app_q[APP_Q][16];
static volatile int s_app_head, s_app_tail;
static volatile int s_app_frames;
/* Pending app launch request, polled by the Python host. */
/* --- idle tracking and the frame watchdog ---------------------------------
 *
 * No battery and no controllable backlight on this board, so "asleep" is drawn rather than switched: after a while
 * with nothing happening the shell returns to the home page (which shows the clock) and every pixel is dimmed on
 * its way to the panel. tg_shell_touch_activity() is called from every place a wearer can act.
 *
 * The same heartbeat catches an application that has stopped returning from tick(): the container calls
 * tg_shell_pump() once per frame, so a gap of seconds means that frame never finished.
 */
static volatile int64_t s_last_activity_us = 1;      /* boot counts as activity */
static volatile int64_t s_last_frame_us;

/* --- notifications ---------------------------------------------------------
 *
 * A phone pushes one line of text and it appears on screen for a few seconds without an application being involved.
 * Deliberately tiny: this is a banner, not a message centre.
 */
void tg_shell_touch_activity(void);
static char s_notify_text[96];
static volatile int64_t s_notify_until_us;
static volatile bool s_notify_fresh;

/* defined with the history ring below, used here first */
static void note_history_add(const char *text);

/* ---- system question dialog ------------------------------------------------
 * When the computer needs an answer it must be able to ask on the glasses, and the wearer must be able to answer with
 * the only two gestures that work everywhere: right means yes, left means no. This is drawn above every page and
 * swallows the other gestures while it is up, so a stray swipe cannot open an application underneath a question.
 */
/* ---- computer pairing in NVS -------------------------------------------------
 * The address and key the phone hands over live in NVS, not on the card. The card in this product wedges and has cost
 * more than one debugging session; pairing must survive that.
 */
static char s_pc_url[128];
static char s_pc_key[80];
static bool s_pc_loaded;

static void pc_load(void)
{
    if (s_pc_loaded) {
        return;
    }
    s_pc_loaded = true;
    nvs_handle_t h;
    if (nvs_open("tgos", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t n = sizeof(s_pc_url);
    if (nvs_get_str(h, "pc_url", s_pc_url, &n) != ESP_OK) {
        s_pc_url[0] = 0;
    }
    n = sizeof(s_pc_key);
    if (nvs_get_str(h, "pc_key", s_pc_key, &n) != ESP_OK) {
        s_pc_key[0] = 0;
    }
    nvs_close(h);
}

void tg_shell_pc_set(const char *url, const char *key)
{
    snprintf(s_pc_url, sizeof(s_pc_url), "%s", url ? url : "");
    snprintf(s_pc_key, sizeof(s_pc_key), "%s", key ? key : "");
    s_pc_loaded = true;
    nvs_handle_t h;
    if (nvs_open("tgos", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "pc_url", s_pc_url);
        nvs_set_str(h, "pc_key", s_pc_key);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "computer pairing stored: %s", s_pc_url);
}

const char *tg_shell_pc_url(void)
{
    pc_load();
    return s_pc_url;
}

const char *tg_shell_pc_key(void)
{
    pc_load();
    return s_pc_key;
}

/* ---- computer link task -----------------------------------------------------
 * The idle-hook approach never ran: the interpreter is owned by the host loop once the container starts, so a pump
 * placed on the supervisor's idle branch is simply not reached. This is a plain FreeRTOS task instead - it needs no
 * interpreter, polls the desktop bridge on its own schedule, raises the system dialog when a question arrives and
 * posts the wearer's gesture back. Everything it touches is a volatile flag or an NVS read.
 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include <fcntl.h>

/* Device table copied from the desktop. The desktop is the only place devices are registered; the glasses keep a
 * read-only copy and hand it to the tool layer through a binding. */
static char s_iot_cache[1500];
static volatile int s_iot_count;
static volatile bool s_iot_want;
/* device command queued from the portal for the link task to deliver */
static char s_iot_cmd[128];
static char s_task_id[16];
static int s_task_wait;   /* 0 idle, 1 poll, 2 skip one pass */
static volatile bool s_iot_cmd_ready;   /* set when the desktop says its table changed */

static void pc_link_http(const char *method, const char *path, const char *body,
                         char *out, int out_len)
{
    /* Single exit. The previous version had several early returns and at least one of them leaked the descriptor:
     * after a handful of polls the glasses stopped issuing requests without panicking, which is what descriptor
     * exhaustion looks like from the outside. */
    int fd = -1;
    struct addrinfo *res = NULL;
    if (out != NULL && out_len > 0) {
        out[0] = 0;
    }
    const char *url = tg_shell_pc_url();
    if (url == NULL || strncmp(url, "http://", 7) != 0) {
        return;
    }
    char host[96];
    snprintf(host, sizeof(host), "%.80s", url + 7);
    int port = 80;
    char *slash = strchr(host, '/');
    if (slash != NULL) {
        *slash = 0;
    }
    char *colon = strrchr(host, ':');
    if (colon != NULL) {
        port = atoi(colon + 1);
        *colon = 0;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char port_s[8];
    snprintf(port_s, sizeof(port_s), "%d", port);
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || res == NULL) {
        ESP_LOGW(TAG, "pc link: resolve failed");
        goto out;
    }
    fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        ESP_LOGW(TAG, "pc link: no descriptor");
        goto out;
    }
    struct timeval tv = {.tv_sec = 0, .tv_usec = 400000};   /* the reply arrives in one burst; waiting 3 s for
                                                              * nothing made every poll look slow */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        ESP_LOGW(TAG, "pc link: connect failed");
        goto out;
    }
    /* build and send the request */
    {
        char req[512];
        const char *key = tg_shell_pc_key();
        const int body_len = (body != NULL) ? (int)strlen(body) : 0;
        int n = snprintf(req, sizeof(req),
                         "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                         "X-Device-Name: TGOS-P4\r\nX-Device-Kind: glasses\r\n",
                         method, path, host);
        if (key != NULL && key[0] != 0) {
            n += snprintf(req + n, sizeof(req) - n, "X-API-Key: %s\r\n", key);
        }
        if (body_len > 0) {
            n += snprintf(req + n, sizeof(req) - n,
                          "Content-Type: application/json\r\nContent-Length: %d\r\n", body_len);
        }
        n += snprintf(req + n, sizeof(req) - n, "\r\n%s", body_len ? body : "");
        if (n <= 0 || n >= (int)sizeof(req)) {
            ESP_LOGW(TAG, "pc link: request too long");
            goto out;
        }
        if (send(fd, req, n, 0) != n) {
            ESP_LOGW(TAG, "pc link: send failed");
            goto out;
        }
    }
    if (out != NULL && out_len > 0) {
        int total = 0;
        while (total < out_len - 1) {
            const int r = recv(fd, out + total, out_len - 1 - total, 0);
            if (r <= 0) {
                break;
            }
            total += r;
            out[total] = 0;
            if (strstr(out, "\"messages\"") != NULL || strstr(out, "\"ok\"") != NULL) {
                break;
            }
        }
    }
out:
    if (fd >= 0) {
        close(fd);
    }
    if (res != NULL) {
        freeaddrinfo(res);
    }
}

/* Discovery over UDP broadcast.
 *
 * A phone that has never seen these glasses cannot know an address to type, and asking the computer only works when
 * one is present. The glasses therefore answer a broadcast probe on this port with their identity, so any device on
 * the same network can find them without a directory.
 */
#define TG_DISC_PORT 9999


/* Announce the glasses on the LAN and look for the computer.
 *
 * The wearer used to hand over the bridge address from the phone, which meant the link died whenever the computer
 * restarted and every field test needed the address re-sent. Announcing on a timer and adopting the computer's
 * answer to our own probe keeps the link alive with no address typed anywhere. Runs beside the responder task
 * instead of inside it: that loop blocks in recvfrom and growing it a timer was where this kept going wrong.
 */
static void tg_announce_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(20000));
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        ESP_LOGW(TAG, "announce: socket failed");
        vTaskDelete(NULL);
        return;
    }
    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    struct timeval tv = { 1, 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bc = { 0 };
    bc.sin_family = AF_INET;
    bc.sin_port = htons(TG_DISC_PORT);
    bc.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    const char *announce = "{\"tgh\":1,\"kind\":\"glasses\",\"name\":\"TGOS-P4\",\"port\":80}";
    char buf[320];
    for (;;) {
        sendto(sock, announce, strlen(announce), 0, (struct sockaddr *)&bc, sizeof(bc));
        const bool need_pc = (tg_shell_pc_url() == NULL || tg_shell_pc_url()[0] == 0);
        if (need_pc) {
            const char *probe = "TGH-DISCOVER";
            sendto(sock, probe, strlen(probe), 0, (struct sockaddr *)&bc, sizeof(bc));
        }
        for (int i = 0; i < 2; i++) {
            struct sockaddr_in from = { 0 };
            socklen_t flen = sizeof(from);
            const int n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
            if (n <= 0) {
                break;
            }
            buf[n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1] = 0;
            if (strstr(buf, "\"api\":\"") == NULL) {
                continue;
            }
            char url[96] = { 0 };
            const char *pa = strstr(buf, "\"api\":\"") + 7;
            size_t o = 0;
            while (*pa != 0 && *pa != '"' && o + 1 < sizeof(url)) {
                url[o++] = *pa++;
            }
            url[o] = 0;
            if (url[0] != 0 && (tg_shell_pc_url() == NULL || strcmp(tg_shell_pc_url(), url) != 0)) {
                tg_shell_pc_set(url, tg_shell_pc_key());
                ESP_LOGI(TAG, "announce: computer found at %s", url);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

static void tg_disc_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(18000));   /* sockets before lwIP is up fault the load */
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        ESP_LOGW(TAG, "discovery: socket failed");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in bind_addr = { 0 };
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(TG_DISC_PORT);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGW(TAG, "discovery: bind %d failed", TG_DISC_PORT);
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "discovery listening on udp/%d", TG_DISC_PORT);
    char buf[64];
    char reply[192];
    for (;;) {
        struct sockaddr_in from = { 0 };
        socklen_t flen = sizeof(from);
        const int n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        buf[n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1] = 0;
        /* Answer only our probe, so a stray datagram on this port does not produce noise. */
        if (strstr(buf, "TGOS-DISCOVER") == NULL) {
            continue;
        }
        char ip[32] = { 0 };
        snprintf(ip, sizeof(ip), "%s", inet_ntoa(from.sin_addr));
        snprintf(reply, sizeof(reply),
                 "{\"tgos\":1,\"name\":\"TGOS-P4\",\"kind\":\"glasses\",\"port\":80,\"ip\":\"%s\"}",
                 ip);
        sendto(sock, reply, strlen(reply), 0, (struct sockaddr *)&from, flen);
        ESP_LOGI(TAG, "discovery: answered %s", ip);
    }
}

static char s_pc_task[160];
static volatile bool s_pc_task_ready;
/* Ack handshake for delegated tasks. The tool used to answer "handed over" the moment it set the flag above, so a
 * send that never left looked identical to one the computer accepted. The link task bumps the sequence only after
 * the POST came back with a task_id, and the tool waits for that before claiming success. */
static volatile int s_pc_ack_seq;
static volatile int s_pc_ack_state;   /* 0 pending, 1 accepted, 2 failed */

static void pc_link_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "pc link: task running, waiting for the network");
    /* The fault happened 1.4 s after boot. lwIP is not up that early, and the portal - whose socket code has always
     * worked - only starts its server once Wi-Fi is associated. Waiting here is the cheapest way to test that theory. */
    vTaskDelay(pdMS_TO_TICKS(15000));
    ESP_LOGI(TAG, "pc link: reading pairing from NVS");
    const char *boot_url = tg_shell_pc_url();
    ESP_LOGI(TAG, "pc link: pairing is '%s'", boot_url ? boot_url : "(null)");
    int asked = 0;
    int last_id = 0;                 /* highest message already consumed */
    int64_t asked_at_us = 0;
    static char body[1024];      /* static, not on the task stack: the first attempt faulted here */
    int iter = 0;
    for (;;) {
        iter++;
        if ((iter % 10) == 1) {
            ESP_LOGI(TAG, "pc link: loop %d asked=%d last_id=%d ans=%d", iter, asked, last_id,
                     (int)tg_shell_ask_answer());
        }
        const char *url = boot_url;
        if (url == NULL || url[0] == 0) {
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        if (asked == 0) {
            if (s_iot_cmd_ready) {
                s_iot_cmd_ready = false;
                pc_link_http("POST", "/api/iot/control", s_iot_cmd, body, sizeof(body));
                ESP_LOGI(TAG, "iot control sent: %s", s_iot_cmd);
                vTaskDelay(pdMS_TO_TICKS(800));
                continue;
            }
            const char *pending_task = tg_shell_pc_task_take();
            if (pending_task != NULL && pending_task[0] != 0) {
                char tbody[900];
                /* Build the JSON defensively. Two separate faults showed up in the field: an unescaped quote made the
                 * body invalid (HTTP 400), and a byte-wise cut through a Chinese character left invalid UTF-8, which is
                 * rejected just the same. Copy whole UTF-8 sequences, escape what JSON needs, and keep enough room. */
                char esc[600];
                size_t eo = 0;
                for (const char *q = pending_task; q != NULL && *q != 0; ) {
                    const unsigned char c = (unsigned char)*q;
                    size_t clen = 1;
                    if ((c & 0xE0) == 0xC0) {
                        clen = 2;
                    } else if ((c & 0xF0) == 0xE0) {
                        clen = 3;
                    } else if ((c & 0xF8) == 0xF0) {
                        clen = 4;
                    }
                    if (clen > 1) {
                        bool whole = (eo + clen + 8 < sizeof(esc));
                        for (size_t k = 1; whole && k < clen; k++) {
                            if (((unsigned char)q[k] & 0xC0) != 0x80) {
                                whole = false;
                            }
                        }
                        if (!whole) {
                            if (eo + clen + 8 >= sizeof(esc)) {
                                break;              /* no room for the whole character */
                            }
                            q++;                    /* broken lead byte: skip it */
                            continue;
                        }
                        memcpy(esc + eo, q, clen);
                        eo += clen;
                        q += clen;
                        continue;
                    }
                    if (c == '"' || c == (char)92) {
                        if (eo + 10 >= sizeof(esc)) {
                            break;
                        }
                        esc[eo++] = (char)92;
                        esc[eo++] = (char)c;
                    } else if (c >= 0x20) {
                        if (eo + 10 >= sizeof(esc)) {
                            break;
                        }
                        esc[eo++] = (char)c;
                    }
                    q++;
                }
                esc[eo] = 0;
                snprintf(tbody, sizeof(tbody),
                         "{\"task\":\"%s\",\"auto_confirm\":false,\"max_iterations\":10}",
                         esc);
                pc_link_http("POST", "/api/agent/task", tbody, body, sizeof(body));
                s_pc_ack_state = (strstr(body, "\"task_id\"") != NULL) ? 1 : 2;
                s_pc_ack_seq++;
                if (s_pc_ack_state != 1) {
                    const char *payload = strstr(body, "\r\n\r\n");
                    ESP_LOGW(TAG, "pc link: task rejected, reply: %.180s",
                             (payload != NULL) ? payload + 4 : body);
                }
                ESP_LOGI(TAG, "pc link: task sent ack=%d (%d bytes back)", s_pc_ack_state, (int)strlen(body));
                /* The reply carries the id, not the answer; poll that one task so the buffer holds the whole reply. */
                {
                    const char *tid = strstr(body, "\"task_id\":\"");
                    s_task_id[0] = 0;
                    if (tid != NULL) {
                        tid += 11;
                        size_t k = 0;
                        while (*tid != 0 && *tid != '"' && k + 1 < sizeof(s_task_id)) {
                            s_task_id[k++] = *tid++;
                        }
                        s_task_id[k] = 0;
                    }
                    s_task_wait = s_task_id[0] != 0 ? 1 : 0;
                }
                vTaskDelay(pdMS_TO_TICKS(1500));
                continue;
            }
            /* A delegated task is acknowledged at once, so its result has to be fetched by id. Without this the
             * wearer saw the request leave and never learned what came of it. */
            if (s_task_wait > 0 && s_task_id[0] != 0) {
                char tpath[80];
                snprintf(tpath, sizeof(tpath), "/api/agent/task/status/%s", s_task_id);
                pc_link_http("GET", tpath, NULL, body, sizeof(body));
                const char *done = strstr(body, "\"status\":\"done\"");
                if (done != NULL) {
                    const char *fin = strstr(done, "\"final\":\"");
                    if (fin != NULL) {
                        fin += 9;
                        char say[120];
                        size_t o = 0;
                        while (*fin != 0 && *fin != '"' && o + 3 < sizeof(say)) {
                            if (*fin == (char)92 && (fin[1] == 'n' || fin[1] == 'r')) {
                                say[o++] = ' ';
                                fin += 2;
                                continue;
                            }
                            if (*fin == (char)92 && fin[1] != 0) {
                                fin++;
                            }
                            say[o++] = *fin++;
                        }
                        say[o] = 0;
                        if (o > 0) {
                            toast_show(say, 7000);
                            ESP_LOGI(TAG, "pc link: answer shown: %s", say);
                        }
                        s_task_wait = 0;
                        s_task_id[0] = 0;
                    }
                }
            }

            /* Device table sync: the desktop is the only place devices are registered, so the glasses pull the list
             * and keep a copy. Refreshed roughly once a minute, which is also when a newly added device appears. */
            static int iot_tick;
            if (s_iot_want || (iot_tick++ % 4) == 0) {
                s_iot_want = false;   /* every ~10 s: a device added on the desktop shows up quickly even
                                            * without a push from that side */
                pc_link_http("GET", "/api/devices", NULL, body, sizeof(body));
                int devices = 0;
                for (const char *q = body; q != NULL && *q != 0; q++) {
                    if (strncmp(q, "\"name\":", 7) == 0) {
                        devices++;
                    }
                }
                if (devices > 0) {
                    /* Cache the body only. The receive buffer starts with the status line and headers, which made the
                     * cached copy invalid JSON on the tool side. */
                    const char *payload = strstr(body, "\r\n\r\n");
                    payload = (payload != NULL) ? payload + 4 : body;
                    snprintf(s_iot_cache, sizeof(s_iot_cache), "%s", payload);
                    s_iot_count = devices;
                    ESP_LOGI(TAG, "iot sync: %d device(s)", devices);
                }
            }
            char path[80];
            snprintf(path, sizeof(path), "/api/glasses/inbox?since=0&limit=4");   /* ids restart with the bridge, so a
                                                                          * remembered since can hide new questions */
            const int64_t t0 = esp_timer_get_time();
            pc_link_http("GET", path, NULL, body, sizeof(body));
            const int64_t dt = (esp_timer_get_time() - t0) / 1000;
            if (dt > 900) {
                ESP_LOGW(TAG, "pc link: poll took %d ms", (int)dt);
            }
            static int polls;
            if ((polls++ % 20) == 0) {
                ESP_LOGI(TAG, "pc link: poll %d msgs=%d", polls, (int)strlen(body));
            }
            if (strstr(body, "\"kind\":\"iot\"") != NULL) {
                s_iot_want = true;      /* the desktop's table moved: fetch on the next pass */
                /* Acknowledge it immediately. Without this the queue hands the same message back on every poll, the
                 * flag is set again and the whole table is re-downloaded every two and a half seconds. */
                const char *arr = strstr(body, "\"messages\"");
                const char *pid3 = (arr != NULL) ? strstr(arr, "\"id\":") : NULL;
                if (pid3 != NULL) {
                    const int iot_id = atoi(pid3 + 5);
                    char ack_iot[48];
                    snprintf(ack_iot, sizeof(ack_iot), "{\"up_to\":%d}", iot_id);
                    pc_link_http("POST", "/api/glasses/ack", ack_iot, body, sizeof(body));
                    ESP_LOGI(TAG, "pc link: iot push received, ack %d", iot_id);
                } else {
                    ESP_LOGW(TAG, "pc link: iot push without an id");
                }
            }
            const char *kind = strstr(body, "\"kind\":\"ask\"");
            if (kind != NULL) {
                const char *pid = strstr(kind, "\"ask_id\":\"");
                const char *ptx = strstr(kind, "\"text\":\"");
                if (pid != NULL) {
                    char ask_id[24] = {0};
                    const char *q1 = pid + 10;   /* "ask_id":" is ten characters, not eleven: the extra byte
                                                      * chopped the first symbol off every identifier */
                    const char *q2 = strchr(q1, '"');
                    if (q2 != NULL && (q2 - q1) < (int)sizeof(ask_id)) {
                        memcpy(ask_id, q1, (size_t)(q2 - q1));
                    }
                    char text[96] = {0};
                    if (ptx != NULL) {
                        const char *t1 = ptx + 8;   /* "text":" is eight characters; +9 ate the first byte of the first character */
                        const char *t2 = strchr(t1, '"');
                        if (t2 != NULL && (t2 - t1) < (int)sizeof(text)) {
                            memcpy(text, t1, (size_t)(t2 - t1));
                        }
                    }
                    /* Parse the id forwards from the start of the message array. Walking backwards from the kind
                     * depended on key order and silently produced zero, which made the ack retire nothing and the same
                     * question come back forever. */
                    int msg_id = 0;
                    {
                        const char *arr = strstr(body, "\"messages\"");
                        const char *pid2 = (arr != NULL) ? strstr(arr, "\"id\":") : NULL;
                        if (pid2 != NULL) {
                            msg_id = atoi(pid2 + 5);
                        }
                        if (msg_id <= 0) {
                            const char *p0 = strstr(body, "\"id\":");
                            if (p0 != NULL) {
                                msg_id = atoi(p0 + 5);
                            }
                        }
                    }
                    /* Locally remember the last question answered. The server-side ack has not been retiring
                     * messages reliably, so without this the same question is raised again and again and the
                     * poller stops fetching because a dialog is always up. */
                    if (strcmp(ask_id, s_pc_ask_id) == 0) {
                        char ack_body2[48];
                        snprintf(ack_body2, sizeof(ack_body2), "{\"up_to\":%d}", msg_id);
                        pc_link_http("POST", "/api/glasses/ack", ack_body2, body, sizeof(body));
                        last_id = msg_id > last_id ? msg_id : last_id;
                        ESP_LOGI(TAG, "pc link: skipping already answered %s (ack up_to=%d)", ask_id, msg_id);
                        vTaskDelay(pdMS_TO_TICKS(s_pc_task_ready ? 100 : 2500));
                        continue;
                    }
                    int is_choice = (strstr(kind, "\"kind\":1") != NULL) ? 1 : 0;
                    ESP_LOGI(TAG, "pc link: question %s id=%d", ask_id, msg_id);
                    tg_shell_ask_show(text, is_choice);
                    asked = 1;
                    asked_at_us = esp_timer_get_time();
                    snprintf(s_pc_ask_id, sizeof(s_pc_ask_id), "%s", ask_id);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(s_pc_task_ready ? 100 : 2500));
            continue;
        }
        const int ans = tg_shell_ask_answer();
        if (ans == 0 && asked_at_us != 0 &&
            (esp_timer_get_time() - asked_at_us) > 30000000) {
            /* Nobody answered. Without this the task waited forever and the poller never resumed, which is why the
             * glasses went quiet after one question and the desktop timed out on every later one. */
            ESP_LOGW(TAG, "pc link: question timed out, resuming");
            tg_shell_ask_reset();
            char payload0[48];
            snprintf(payload0, sizeof(payload0), "{\"ask_id\":\"%s\",\"answer\":0}", s_pc_ask_id);
            pc_link_http("POST", "/api/glasses/answer", payload0, body, sizeof(body));
            char ack0[48];
            snprintf(ack0, sizeof(ack0), "{\"up_to\":%d}", s_pc_ask_msg_id);
            pc_link_http("POST", "/api/glasses/ack", ack0, body, sizeof(body));
            last_id = s_pc_ask_msg_id;
            asked = 0;
            asked_at_us = 0;
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }
        if (ans == 1 || ans == 2) {
            char payload[64];
            snprintf(payload, sizeof(payload), "{\"ask_id\":\"%s\",\"answer\":%d}", s_pc_ask_id, ans);
            pc_link_http("POST", "/api/glasses/answer", payload, body, sizeof(body));
            /* retire it, otherwise the next poll hands the same question back and the wearer answers it twice */
            char ack_body[48];
            snprintf(ack_body, sizeof(ack_body), "{\"up_to\":%d}", s_pc_ask_msg_id);
            pc_link_http("POST", "/api/glasses/ack", ack_body, body, sizeof(body));
            last_id = s_pc_ask_msg_id;
            asked_at_us = 0;
            ESP_LOGI(TAG, "pc link: answered %d, ack %d", ans, s_pc_ask_msg_id);
            asked = 0;
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* A task queued by the wearer for the desktop agent. Stored in a fixed buffer because it crosses from the HTTP
 * handler task to the link task; the link task empties it. */


int tg_shell_iot_count(void)
{
    return s_iot_count;
}

const char *tg_shell_iot_json(void)
{
    return s_iot_cache;
}

const char *tg_shell_ai_tool(void)
{
    return s_ai_tool;
}

const char *tg_shell_ai_reply(void)
{
    return s_ai_reply;
}

int tg_shell_ai_calls(void)
{
    return s_ai_calls;
}

void tg_shell_iot_cmd_set(const char *device, const char *command)
{
    snprintf(s_iot_cmd, sizeof(s_iot_cmd), "{\"device\":\"%s\",\"command\":\"%s\"}", device, command);
    s_iot_cmd_ready = true;
}

void tg_shell_pc_task_set(const char *text)
{
    snprintf(s_pc_task, sizeof(s_pc_task), "%s", text ? text : "");
    s_pc_ack_state = 0;
    s_pc_task_ready = true;
}

int tg_shell_pc_ack_seq(void)
{
    return s_pc_ack_seq;
}

int tg_shell_pc_ack_state(void)
{
    return s_pc_ack_state;
}

const char *tg_shell_pc_task_take(void)
{
    if (!s_pc_task_ready) {
        return NULL;
    }
    s_pc_task_ready = false;
    return s_pc_task;
}

void tg_shell_pc_link_start(void)
{
    static bool started;
    if (started) {
        return;
    }
    started = true;
    /* bigger stack than the first attempt: the HTTP buffers plus lwIP's own frames did not fit in 6 KiB */
    xTaskCreate(tg_disc_task, "tg_disc", 4096, NULL, 2, NULL);
    xTaskCreate(tg_announce_task, "tg_ann", 4096, NULL, 2, NULL);
    const BaseType_t rc = xTaskCreate(pc_link_task, "tg_pc_link", 16384, NULL, 2, NULL);
    ESP_LOGI(TAG, "pc link: xTaskCreate rc=%d", (int)rc);
}
void tg_shell_ask_show(const char *text, int kind)
{
    s_modal_kind = (kind == 1) ? 1 : 0;
    s_modal_flash_side = 0;
    s_modal_flash_us = 0;
    snprintf(s_modal_text, sizeof(s_modal_text), "%s", text ? text : "");
    s_modal_answer = 0;
    s_modal_prev_page = (int)s_page;
    s_modal_live = 1;
    tg_shell_touch_activity();
    s_redraw = true;
}

int tg_shell_ask_answer(void)
{
    return s_modal_answer;
}

bool tg_shell_ask_live(void)
{
    return s_modal_live != 0;
}

void tg_shell_ask_reset(void)
{
    s_modal_live = 0;
    s_modal_answer = 0;
    s_modal_flash_side = 0;
    s_modal_flash_us = 0;
    s_redraw = true;
}

void tg_shell_notify_push(const char *text)
{
    if (text == NULL) {
        return;
    }
    snprintf(s_notify_text, sizeof(s_notify_text), "%s", text);
    note_history_add(text);                                  /* also keep it for the notification page */
    /* Audible cue wherever the wearer is: two quick high blips, deliberately not the wake-word prompt so the two
     * cannot be confused. Throttled so a burst of notifications does not turn into a siren, and skipped while the
     * assistant owns the audio path. */
    {
        static int64_t s_beep_last_us;
        const int64_t beep_now = esp_timer_get_time();
        const bool idle_audio = (s_ai_state == 0);
        if (idle_audio && (beep_now - s_beep_last_us) > 700000) {
            s_beep_last_us = beep_now;
            tg_audio_tone(1800, 55);
            tg_audio_tone(1500, 55);
        }
    }
    s_notify_until_us = esp_timer_get_time() + 5000000;      /* five seconds on screen */
    s_notify_fresh = true;
    tg_shell_touch_activity();
}

bool tg_shell_notify_active(void)
{
    return s_notify_fresh || esp_timer_get_time() < s_notify_until_us;
}

const char *tg_shell_notify_text(void)
{
    return s_notify_text;
}

void tg_shell_notify_clear(void)
{
    s_notify_fresh = false;
    s_notify_until_us = 0;
}

/* ---- notification history --------------------------------------------------
 * The banner above shows one line for five seconds. The wearer also wants to look back at what arrived while the
 * screen was busy, so every push is appended here and listed on PAGE_NOTIFY, reached by swiping left from the clock.
 * A short ring of short lines on purpose: the panel is 160x80 and the memory belongs to the display.
 */
#define NOTE_MAX 8
#define NOTE_LEN 62
static char s_note_lines[NOTE_MAX][NOTE_LEN];
static int s_note_count;
static int s_note_sel;

static void note_history_add(const char *text)
{
    if (text == NULL || text[0] == 0) {
        return;
    }
    /* newest first: shift the older ones down */
    const int last = (s_note_count < NOTE_MAX) ? s_note_count : NOTE_MAX - 1;
    for (int i = last; i > 0; i--) {
        memcpy(s_note_lines[i], s_note_lines[i - 1], NOTE_LEN);
    }
    snprintf(s_note_lines[0], NOTE_LEN, "%s", text);
    if (s_note_count < NOTE_MAX) {
        s_note_count++;
    }
    s_note_sel = 0;
}

/* ---- link status shown on the clock page -----------------------------------
 * The wearer needs one glance to know whether the glasses are on their own: a phone icon crossed out when nothing is
 * paired, a phone with a Bluetooth mark once the phone is connected, and a monitor beside it when the computer has also
 * been provisioned. Drawn in C because the clock page must show it even with no application running.
 */
static volatile bool s_link_phone;
static volatile bool s_link_pc;

void tg_shell_link_state(int phone, int pc)
{
    const bool p1 = phone != 0;
    const bool p2 = pc != 0;
    if (p1 == s_link_phone && p2 == s_link_pc) {
        return;
    }
    s_link_phone = p1;
    s_link_pc = p2;
    s_redraw = true;
}

/* Deleting an entry: the list is a ring of lines, so removal is a shift. Driven by the left swipe, which inside the
 * notification centre means "throw this one away" rather than "go back". */
static volatile int s_note_del_idx = -1;
static volatile int64_t s_note_del_us;

static void note_delete(int idx)
{
    if (idx < 0 || idx >= s_note_count) {
        return;
    }
    for (int i = idx; i + 1 < s_note_count; i++) {
        memcpy(s_note_lines[i], s_note_lines[i + 1], NOTE_LEN);
    }
    s_note_count--;
    if (s_note_sel >= s_note_count) {
        s_note_sel = s_note_count > 0 ? s_note_count - 1 : 0;
    }
}

int tg_shell_note_count(void)
{
    return s_note_count;
}

const char *tg_shell_note_line(int i)
{
    if (i < 0 || i >= s_note_count) {
        return "";
    }
    return s_note_lines[i];
}

/* Draw or retire the banner. Called from both frame loops: the supervisor when nothing is open, and the application
 * pump while an app runs - only one of them runs at any moment. */
static void notify_banner(void)
{
    static bool shown;
    if (tg_shell_notify_active()) {
        tg_disp_fill(0, 0, 160, 13, 0x0000);
        tg_disp_text(2, 2, tg_shell_notify_text(), 0xFFFF, -1, 1);
    if (s_modal_live) { draw_modal(); }   /* last layer: nothing may draw over a question */
        tg_disp_flush();
        shown = true;
    } else if (shown) {
        shown = false;
        s_redraw = true;
    }
}

/* Set by the MicroPython container when one of its frames overruns. While it is set, a right gesture leaves the
 * application unconditionally: the container cannot service gestures itself when it is stuck. */
static volatile bool s_py_hang;

void tg_shell_py_hang(bool on)
{
    if (s_py_hang != on) {
        ESP_LOGW(TAG, "python hang flag %s", on ? "set" : "cleared");
    }
    s_py_hang = on;
    if (on) {
        s_redraw = true;
    }
}

bool tg_shell_py_hung(void)
{
    return s_py_hang;
}

/* Activity, from the point of view of the system rather than the sensor.
 *
 * The idle policy asks "has the wearer interacted", but what it really needs is "is anything happening that the
 * wearer asked for". Gestures are only one source: a console request, a notification arriving, a package being
 * installed or a page being changed are all activity, and when the device is driven from a console there are no
 * gestures at all, so a gesture-only timer sits permanently in the idle state and the policy starts taking the page
 * away from whatever is on screen.
 *
 * Application frames are deliberately NOT activity: an application drawing itself is not a person using the device,
 * and counting it would mean the screen never dims while an app is open.
 *
 * The source name is kept so a log says who reported it; repeated reports are throttled to one line every 2 s so a
 * console polling loop cannot flood the log.
 */
void tg_shell_activity(const char *src)
{
    static int64_t last_log_us;
    static char last_src[12];
    const int64_t now = esp_timer_get_time();
    tg_shell_touch_activity();
    if (src != NULL && now - last_log_us > 2000000) {
        if (strncmp(last_src, src, sizeof(last_src)) != 0) {
            ESP_LOGI(TAG, "activity: %s", src);
            snprintf(last_src, sizeof(last_src), "%s", src);
        }
        last_log_us = now;
    }
}

void tg_shell_touch_activity(void)
{
    s_last_activity_us = esp_timer_get_time();
}

static void idle_policy(void);

int tg_shell_idle_ms(void)
{
    const int64_t now = esp_timer_get_time();
    return (int)((now - s_last_activity_us) / 1000);
}

/* One application frame finished. False means the previous one took seconds. */
bool tg_shell_frame_heartbeat(void)
{
    const int64_t now = esp_timer_get_time();
    const int64_t last = s_last_frame_us;
    s_last_frame_us = now;
    if (last != 0 && (now - last) > 3000000) {
        ESP_LOGW(TAG, "application frame stalled for %d ms", (int)((now - last) / 1000));
        return false;
    }
    return true;
}

static char s_app_req[24];
static volatile int s_frames;          /* rendered frames (diagnostics) */
static volatile int64_t s_guide_fb_us; /* when the feedback was shown */
static volatile int s_volume = 100; /* 0..100（默认音量按用户要求设为 100） */
static volatile int64_t s_vol_until_us; /* show the volume bar until then */
static volatile char s_last_gesture[12];

/* home grid */
#define GRID_COLS 3
#define GRID_ROWS 2
#define GRID_X0 3
#define GRID_Y0 14
#define GRID_CW 52
#define GRID_CH 31

static const char *k_home_items[GRID_COLS * GRID_ROWS] = {
    "时钟", "设置", "相机",
    "音乐", "记录", "关于",
};

static const char *k_page_names[PAGE_COUNT] = {"splash", "home", "menu", "settings", "guide", "app", "apps",
                                 "assistant", "camera", "gallery", "recorder", "notify"};

/* ------------------------------------------------------------------ draw */

typedef enum { REQ_FWD, REQ_HORIZ, REQ_VERT, REQ_CW } guide_req_t;

typedef struct {
    const char *title;
    const char *line1;
    const char *line2;
    const char *hint;
    guide_req_t req;
} guide_step_t;

static const guide_step_t k_guide[] = {
    {"1 配网", AP_NAME, "192.168.4.1", "联网后 靠近确认", REQ_FWD},
    {"2 左右", "左右扫动", "移动光标", "请左右扫一下", REQ_HORIZ},
    {"3 上下", "上下扫动", "移动光标", "请上下扫一下", REQ_VERT},
    {"4 确认", "靠近 确认", "远离 退出", "请把手靠近", REQ_FWD},
    /* The volume step asked for a clockwise turn. That gesture is hard to produce with this sensor and it
     * stalled the walkthrough on step five; volume stays on the settings page. */
    {"5 完成", "手势已掌握", "靠近进入主屏", "靠近结束", REQ_FWD},
};

#define GUIDE_STEPS ((int)(sizeof(k_guide) / sizeof(k_guide[0])))

/* ---------------------------------------------------------- tiny graphics */

static void px(int x, int y, uint16_t c)
{
    if (x >= 0 && x < TG_DISP_W && y >= 0 && y < TG_DISP_H) {
        tg_disp_fill(x, y, 1, 1, c);
    }
}

static void line(int x0, int y0, int x1, int y1, uint16_t c)
{
    int dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx - dy;
    while (1) {
        px(x0, y0, c);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx) { err += dx; y0 += sy; }
    }
}

static void circle(int cx, int cy, int r, uint16_t c)
{
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        px(cx + x, cy + y, c); px(cx + y, cy + x, c);
        px(cx - y, cy + x, c); px(cx - x, cy + y, c);
        px(cx - x, cy - y, c); px(cx - y, cy - x, c);
        px(cx + y, cy - x, c); px(cx + x, cy - y, c);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

static void disc(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r * r) {
                px(cx + dx, cy + dy, c);
            }
        }
    }
}

/* horizontal double arrow */
static void arrow_h(int cx, int cy, int len, uint16_t c)
{
    line(cx - len, cy, cx + len, cy, c);
    line(cx + len, cy, cx + len - 4, cy - 4, c);
    line(cx + len, cy, cx + len - 4, cy + 4, c);
    line(cx - len, cy, cx - len + 4, cy - 4, c);
    line(cx - len, cy, cx - len + 4, cy + 4, c);
}

/* vertical double arrow */
static void arrow_v(int cx, int cy, int len, uint16_t c)
{
    line(cx, cy - len, cx, cy + len, c);
    line(cx, cy - len, cx - 4, cy - len + 4, c);
    line(cx, cy - len, cx + 4, cy - len + 4, c);
    line(cx, cy + len, cx - 4, cy + len - 4, c);
    line(cx, cy + len, cx + 4, cy + len - 4, c);
}

/* Three stacked arcs, blinking in sequence: reads as "WiFi". */
static void wifi_icon(int cx, int cy, int phase)
{
    disc(cx, cy, 2, C_ACCENT);
    for (int idx = 0; idx < 3; idx++) {
        const int r = 7 + idx * 6;
        const uint16_t c = (((phase + idx) % 3) != 0) ? C_ACCENT : C_DIM;
        for (int x = -r; x <= r; x++) {
            int y = 0;
            while ((y + 1) * (y + 1) <= r * r - x * x) {
                y++;
            }
            px(cx + x, cy - y, c);
        }
    }
}

/* clockwise rotation marker: a dot travelling around a circle */
static const int8_t k_cos24[24] = {
    100, 97, 87, 71, 50, 26, 0, -26, -50, -71, -87, -97,
    -100, -97, -87, -71, -50, -26, 0, 26, 50, 71, 87, 97
};
static const int8_t k_sin24[24] = {
    0, 26, 50, 71, 87, 97, 100, 97, 87, 71, 50, 26,
    0, -26, -50, -71, -87, -97, -100, -97, -87, -71, -50, -26
};

static void rotate_marker(int cx, int cy, int r, int deg, uint16_t c)
{
    const int idx = ((deg % 360) + 360) % 360 / 15;
    const int x = cx + (r * k_cos24[idx]) / 100;
    const int y = cy - (r * k_sin24[idx]) / 100;
    disc(x, y, 3, c);
}

/* right-pointing check mark */
static void check_mark(int x, int y, int size, uint16_t c)
{
    line(x, y + size / 2, x + size / 3, y + size, c);
    line(x + size / 3, y + size, x + size, y, c);
}

/* ------------------------------------------------------------- guide page */

static void draw_guide(void)
{
    if (s_guide_step >= GUIDE_STEPS) {
        s_guide_step = GUIDE_STEPS - 1;
    }
    const guide_step_t *st = &k_guide[s_guide_step];

    /* Clear the whole panel: the top band used to be left to the previous page,
     * which is why rows 0..BAR_H showed whatever was on screen before. */
    tg_disp_fill(0, 0, TG_DISP_W, TG_DISP_H, C_BG);

    /* ---- left: animated illustration (x 4..76) ---- */
    const int ax = 38, ay = 41;
    const int phase = s_anim % 20;
    switch (s_guide_step) {
    case 0:
        wifi_icon(ax, ay - 4, s_anim % 3);
        break;
    case 1: { /* sliding hand left <-> right */
        const int off = (phase < 10) ? (phase - 5) * 3 : (15 - phase) * 3;
        arrow_h(ax, ay, 20, C_DIM);
        disc(ax + off, ay, 5, C_ACCENT);
        break;
    }
    case 2: { /* sliding up <-> down */
        const int off = (phase < 10) ? (phase - 5) * 2 : (15 - phase) * 2;
        arrow_v(ax, ay, 18, C_DIM);
        disc(ax, ay + off, 5, C_ACCENT);
        break;
    }
    case 3: { /* approach: ring shrinking towards the sensor */
        const int r = 22 - (phase % 10) * 2;
        circle(ax, ay, r, C_ACCENT);
        circle(ax, ay, 4, C_DIM);
        break;
    }
    case 4: { /* clockwise marker around a circle + live volume */
        circle(ax, ay, 16, C_DIM);
        rotate_marker(ax, ay, 16, s_anim * 24, C_ACCENT);
        char v[8];
        snprintf(v, sizeof(v), "%d", s_volume);
        tg_disp_text(ax - tg_disp_text_width(v, 1) / 2, ay - 6, v, C_ACCENT, -1, 1);
        break;
    }
    default:
        check_mark(ax - 14, ay - 10, 28, C_ACCENT);
        break;
    }

    /* ---- right: text (x 82..158) ---- */
    tg_disp_text(82, BAR_H + 2, st->title, C_ACCENT, -1, 1);
    tg_disp_text(82, BAR_H + 20, st->line1, C_FG, -1, 1);
    tg_disp_text(82, BAR_H + 36, st->line2, C_FG, -1, 1);

    /* ---- footer: challenge state ---- */
    const int64_t now = esp_timer_get_time();
    const bool fb_alive = (now - s_guide_fb_us) < 1500000;
    const char *footer = st->hint;
    uint16_t color = C_DIM;
    if (fb_alive && s_guide_fb == 2) {
        footer = "未识别 再试一次";
        color = 0xF800;
    } else if (fb_alive && s_guide_fb == 1) {
        footer = "通过";
        color = C_ACCENT;
    }
    tg_disp_text(4, TG_DISP_H - 14, footer, color, -1, 1);

    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%d/%d", s_guide_step + 1, GUIDE_STEPS);
    tg_disp_text(TG_DISP_W - tg_disp_text_width(cnt, 1) - 2, TG_DISP_H - 14, cnt, C_DIM, -1, 1);

    /* slim progress bar along the very bottom edge */
    tg_disp_fill(0, TG_DISP_H - 2, TG_DISP_W, 2, 0x2104);
    tg_disp_fill(0, TG_DISP_H - 2, TG_DISP_W * (s_guide_step + 1) / GUIDE_STEPS, 2, C_ACCENT);
}


/* Set the volume and show the same overlay the rotate gesture shows. The assistant's volume
 * tool and the gesture therefore look identical to the wearer. */
void tg_shell_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    s_volume = volume;
    tg_audio_set_volume(volume);
    s_vol_until_us = esp_timer_get_time() + 1500000;
    s_redraw = true;
}

int tg_shell_volume(void)
{
    return s_volume;
}



/* Volume bar, shown for a moment after a clockwise/counter-clockwise gesture. */
static void draw_volume_overlay(void)
{
    if (esp_timer_get_time() > s_vol_until_us) {
        return;
    }
    const int w = TG_DISP_W - 60;
    const int x = 30;
    const int y = TG_DISP_H - 14;
    tg_disp_fill(x - 2, y - 2, w + 4, 12, C_BG);
    tg_disp_fill(x, y, w, 8, 0x2104);
    tg_disp_fill(x, y, w * s_volume / 100, 8, C_ACCENT);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d", s_volume);
    tg_disp_text(x + w + 4, y - 1, buf, C_FG, -1, 1);
}

static uint16_t lerp565(uint16_t a, uint16_t b, int t, int max)
{
    if (max <= 0) {
        return a;
    }
    const int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
    const int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
    const int r = ar + (br - ar) * t / max;
    const int g = ag + (bg - ag) * t / max;
    const int bl = ab + (bb - ab) * t / max;
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

/* ---------------------------------------------------------- boot splash ---- */

/* Liquid colour field: a cyclic palette (magenta -> violet -> blue -> back) is
 * sampled per column with a phase that drifts with time and with the row band,
 * which reads as ink slowly flowing behind the wordmark. Integer maths only, and
 * the palette is built once, so the whole frame costs a few hundred fills. */
#define SPLASH_STOPS 6

static uint16_t s_splash_pal[256];
static bool s_splash_pal_ready;

static bool splash_out_alloc(void)
{
    if (s_splash_wall == NULL) {
        s_splash_wall = heap_caps_malloc(TG_DISP_W * TG_DISP_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    if (s_splash_home == NULL) {
        s_splash_home = heap_caps_malloc(TG_DISP_W * TG_DISP_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    return s_splash_wall != NULL && s_splash_home != NULL;
}

/* Capture the two layers the transition blends between. */
static void splash_out_begin(void)
{
    if (!splash_out_alloc()) {
        return;
    }
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }

    const tg_page_t saved = s_page;

    s_page = PAGE_HOME;
    s_force_wallpaper_only = true;
    render_page();
    s_force_wallpaper_only = false;
    memcpy(s_splash_wall, fb, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));

    render_page();
    memcpy(s_splash_home, fb, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));

    s_page = saved;
    s_splash_out = true;
    s_splash_out_us = esp_timer_get_time();
    s_redraw = true;
}

/* Three phases over SPLASH_OUT_MS: 0-40% fade the animation to black,
 * 40-70% bring the wallpaper up, 70-100% fade the widgets in. */
static void splash_out_draw(void)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL || s_splash_wall == NULL || s_splash_home == NULL) {
        return;
    }
    const int64_t t = (esp_timer_get_time() - s_splash_out_us) / 1000;

    if (t < 480) {
        /* keep the animation running underneath while it dims */
        const int a = (int)((t * 255) / 480);
        for (int i = 0; i < TG_DISP_W * TG_DISP_H; i++) {
            fb[i] = lerp565(fb[i], 0x0000, a, 255);
        }
    } else if (t < 840) {
        const int a = (int)(((t - 480) * 255) / 360);
        for (int i = 0; i < TG_DISP_W * TG_DISP_H; i++) {
            fb[i] = lerp565(0x0000, s_splash_wall[i], a, 255);
        }
    } else {
        const int a = (int)(((t - 840) * 255) / 360);
        for (int i = 0; i < TG_DISP_W * TG_DISP_H; i++) {
            fb[i] = lerp565(s_splash_wall[i], s_splash_home[i], a > 255 ? 255 : a, 255);
        }
    }
    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
}

static void splash_sin_build(void)
{
    for (int i = 0; i < 256; i++) {
        s_sin[i] = (int16_t)(sinf((float)i * 6.2831853f / 256.0f) * 1023.0f);
    }
    s_sin_ready = true;
}

static void splash_palette_build(void)
{
    static const uint16_t stops[SPLASH_STOPS] = {
        0xF9F1, /* rose     (255, 60,140) */
        0xD9B6, /* magenta  (215, 75,190) */
        0x9C1E, /* violet   (155, 45,235) */
        0x3ABE, /* blue     ( 60, 80,240) */
        0x9C1E, /* violet again */
        0xD9B6, /* and back towards rose: the loop closes without a seam */
    };
    const int seg = 256 / (SPLASH_STOPS - 1);
    for (int i = 0; i < 256; i++) {
        const int a = i / seg;
        const int b = (a + 1 < SPLASH_STOPS) ? a + 1 : SPLASH_STOPS - 1;
        const int t = i % seg;
        s_splash_pal[i] = lerp565(stops[a], stops[b], t, seg);
    }
    s_splash_pal_ready = true;
}

static void draw_splash(void)
{
    if (!s_splash_pal_ready) {
        splash_palette_build();
    }
    if (!s_sin_ready) {
        splash_sin_build();
    }

    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }

    const int64_t t = (esp_timer_get_time() - s_splash_us) / 1000;

    /* the screen wakes up instead of snapping on */
    int ramp = (int)((t * 1000) / SPLASH_FADE_IN_MS);
    if (ramp > 1000) {
        ramp = 1000;
    }

    /* the field drifts towards the upper left corner */
    const int drift_x = (int)((t * 70) / 1000);
    const int drift_y = (int)((t * 45) / 1000);
    const int spin = (int)(t / 12);

    /* three soft blobs ride with the same drift */
    int bx[3];
    int by[3];
    for (int b = 0; b < 3; b++) {
        bx[b] = (TG_DISP_W * (b + 1)) / 4 - drift_x - b * 9;
        by[b] = (TG_DISP_H * (b + 1)) / 4 - drift_y + ((b & 1) ? 6 : -6);
    }
    const int blob_r = 32;
    const int blob_r2 = blob_r * blob_r;

    const int fade_from = TG_DISP_H * 55 / 100;

    for (int y = 0; y < TG_DISP_H; y++) {
        const int row = y * TG_DISP_W;

        /* bottom carries the colour, top dissolves (same family as the wallpaper) */
        int shape;
        if (y >= fade_from) {
            shape = 255;
        } else {
            const int q = (y * 255) / fade_from;
            shape = (q * q) / 255;
        }

        const int v = y + drift_y;

        for (int x = 0; x < TG_DISP_W; x++) {
            const int u = x + drift_x;

            /* two waves crossing: the interference is what reads as liquid */
            const int a1 = s_sin[((u * 2 + v * 3) >> 2) & 255];
            const int a2 = s_sin[((u * 3 - v * 2 + spin) >> 2) & 255];
            const int w = (a1 + a2) >> 1;              /* -1023..1023 */
            int phase = ((w >> 3) + spin) & 255;

            int lift = 0;
            for (int b = 0; b < 3; b++) {
                const int ddx = x - bx[b];
                const int ddy = y - by[b];
                /* Cheap bound before squaring: pins the arithmetic far below int32 overflow whatever the
                 * caller does with bx/by. */
                if (ddx < -256 || ddx > 256 || ddy < -256 || ddy > 256) {
                    continue;
                }
                const int d2 = ddx * ddx + ddy * ddy;
                if (d2 < blob_r2) {
                    lift += (70 * (blob_r2 - d2)) / blob_r2;
                }
            }

            int bright = (shape * ramp) / 1000 + (lift * ramp) / 1000;
            if (bright > 255) {
                bright = 255;
            }
            fb[row + x] = lerp565(0x0000, s_splash_pal[phase], bright, 255);
        }
    }

    /* ---- the wordmark, one letter at a time ----------------------------- */
    const int scale = 4;
    const int glyph_w = 5 * scale;
    const int glyph_h = 7 * scale;
    const int gap = scale;
    const int total_w = 4 * glyph_w + 3 * gap;
    int px = (TG_DISP_W - total_w) / 2;
    const int py = (TG_DISP_H - glyph_h) / 2 - 2;

    for (int i = 0; i < 4; i++) {
        const int lt = (int)(t - k_letter_start[i]);
        if (lt > 0) {
            int a = (lt * 255) / SPLASH_LETTER_FADE;
            if (a > 255) {
                a = 255;
            }
            const uint8_t *glyph = k_font5x7[(uint8_t)k_word[i] - FONT5X7_FIRST];
            for (int gy = 0; gy < 7; gy++) {
                for (int gx = 0; gx < 5; gx++) {
                    if (((glyph[gy] >> (4 - gx)) & 1) == 0) {
                        continue;
                    }
                    for (int sy = 0; sy < scale; sy++) {
                        const int ry = py + gy * scale + sy;
                        if (ry < 0 || ry >= TG_DISP_H - 2) {
                            continue;
                        }
                        for (int sx = 0; sx < scale; sx++) {
                            const int rx = px + gx * scale + sx;
                            if (rx < 0 || rx >= TG_DISP_W - 1) {
                                continue;
                            }
                            /* soft shadow keeps the glyph readable on the field */
                            const int sidx = (ry + 2) * TG_DISP_W + (rx + 1);
                            fb[sidx] = lerp565(fb[sidx], 0x0000, (a * 110) / 255, 255);
                            const int idx = ry * TG_DISP_W + rx;
                            fb[idx] = lerp565(fb[idx], 0xFFFF, a, 255);
                        }
                    }
                }
            }
        }
        px += glyph_w + gap;
    }

    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
}

/* ------------------------------------------------------------- wallpaper ---- */

/* The glasses pass black through almost completely, so the wallpaper keeps a
 * mid-tone luminance everywhere: white text and icons stay readable on it and
 * the panel never looks like a transparent rectangle. */
/* ---- the liquid wallpaper ------------------------------------------------
 * Same field the splash uses: two crossing waves plus three drifting blobs, read
 * through the boot palette. Direction of the reveal is per page: the home screen
 * rises from the bottom, everything whose content sits low (menu, settings, app
 * manager) wipes down from the top.
 */
#define WALL_REVEAL_MS 700

static int64_t s_wall_t0;            /* animation clock */
static int64_t s_wall_reveal_us;     /* 0 = revealed */
static int s_wall_dir = 1;           /* +1 top -> down, -1 bottom -> up */
static int s_wall_last_page = -1;
static int64_t s_wall_tick_us;

/* drifting orbs: WALL_ORBS live at a time, each one born at a pseudo-random spot,
 * carried by the same drift as the field and dying after WALL_ORB_LIFE ms */
#define WALL_ORBS       5
#define WALL_ORB_LIFE   2600
static int s_orb_x[WALL_ORBS];
static int s_orb_y[WALL_ORBS];
static int s_orb_r[WALL_ORBS];
static int32_t s_orb_life[WALL_ORBS];
static uint32_t s_orb_rng = 0x2545F491;
static int64_t s_orb_last_ms;

static uint32_t orb_rand(void)
{
    s_orb_rng ^= s_orb_rng << 13;
    s_orb_rng ^= s_orb_rng >> 17;
    s_orb_rng ^= s_orb_rng << 5;
    return s_orb_rng;
}

static void orb_tick(void)
{
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (s_orb_last_ms == 0) {
        s_orb_last_ms = now_ms;
    }
    const int dt = (int)(now_ms - s_orb_last_ms);
    s_orb_last_ms = now_ms;

    for (int o = 0; o < WALL_ORBS; o++) {
        if (s_orb_life[o] > 0) {
            /* drift with the current, slightly faster than the field */
            s_orb_x[o] -= (dt * 16) / 1000;
            s_orb_y[o] -= (dt * 10) / 1000;
            s_orb_life[o] -= dt;
            if (s_orb_x[o] < -12) {
                s_orb_x[o] = TG_DISP_W + 12;
            }
            if (s_orb_y[o] < -12) {
                s_orb_y[o] = TG_DISP_H + 12;
            }
            continue;
        }
        /* dead: respawn after a random pause, not every frame */
        if ((orb_rand() & 0x3F) != 0) {
            continue;
        }
        s_orb_x[o] = 8 + (int)(orb_rand() % (TG_DISP_W + 16)) - 8;
        s_orb_y[o] = 8 + (int)(orb_rand() % (TG_DISP_H + 16)) - 8;
        s_orb_r[o] = 2 + (int)(orb_rand() % 5);
        s_orb_life[o] = WALL_ORB_LIFE;
    }
}

static void wall_begin(int dir)
{
    s_wall_dir = dir;
    s_wall_reveal_us = esp_timer_get_time();
    s_wall_t0 = esp_timer_get_time();
}

static int64_t s_wall_draw_us;      /* last frame the wallpaper pushed */
static int64_t s_wall_due_us;       /* when the next one is due; 0 = not scheduled */

/* True when the wallpaper has a frame waiting. The loop asks this instead of polling. */
static bool tg_wall_due(void)
{
    return s_wall_due_us != 0 && esp_timer_get_time() >= s_wall_due_us;
}

static void draw_wallpaper(void)
{
    if (!s_splash_pal_ready) {
        splash_palette_build();
    }
    if (!s_sin_ready) {
        splash_sin_build();
    }
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }

    /* 静止页面最多十五帧每秒；**转场期间不限**。
     *
     * 整个面板每帧都要重画，而 40 MHz 下一帧约十毫秒，18 帧每秒的推送看着不均匀，也是画面抖动的来源。
     * 上一版把转场也一起限了，动画就没了——所以这里只在没有页面动画时才限速。 */
    const int64_t wall_now = esp_timer_get_time();
    if (!s_wall_force && !s_page_anim_on && s_wall_draw_us != 0 && (wall_now - s_wall_draw_us) < 66000) {
        /* Too soon. Say when the next frame is due instead of leaving the animation frozen: an early
         * return here used to stop the shell from ever asking for another frame, and the wallpaper sat
         * still until the next clock tick - one frame per second. */
        s_wall_due_us = s_wall_draw_us + 66000;
        return;
    }
    s_wall_draw_us = wall_now;
    s_wall_due_us = 0;

    const int64_t t = (esp_timer_get_time() - s_wall_t0) / 1000;
    orb_tick();

    /* reveal progress: 0..1000 */
    int reveal = 1000;
    if (s_wall_reveal_us != 0) {
        const int64_t dt = (esp_timer_get_time() - s_wall_reveal_us) / 1000;
        reveal = (int)((dt * 1000) / WALL_REVEAL_MS);
        if (reveal >= 1000) {
            reveal = 1000;
            s_wall_reveal_us = 0;
        }
    }
    const int rows = TG_DISP_H * reveal / 1000;

    /* Texture flow: masked, so the sin lookups stay periodic for ever. */
    const int drift_x = (int)((t * 45) / 1000) & 1023;
    const int drift_y = (int)((t * 28) / 1000) & 1023;
    const int spin = (int)(t / 16) & 255;

    /* Blob positions: a bounded wobble, NOT a linear drift.
     *
     * They used to move as "base - t * speed", which grows without limit: after two hours the offset reached
     * 324000 px, ddx*ddx overflowed int32, the wrapped value went negative, and every pixel then satisfied
     * d2 < blob_r2 - the whole panel lit up. Before that stage the overflow pushed d2 far positive and the
     * blobs vanished completely. A bounded oscillation keeps the same calm motion and can never overflow. */
    const int wob_x = (int)(s_sin[((t / 40) & 255)] * 26) / 255;
    const int wob_y = (int)(s_sin[(((t / 55) + 128) & 255)] * 16) / 255;

    int bx[3];
    int by[3];
    for (int b = 0; b < 3; b++) {
        bx[b] = (TG_DISP_W * (b + 1)) / 4 + wob_x - b * 7;
        by[b] = (TG_DISP_H * (b + 1)) / 4 + wob_y + ((b & 1) ? 5 : -5);
    }
    const int blob_r = 36;
    const int blob_r2 = blob_r * blob_r;

    for (int y = 0; y < TG_DISP_H; y++) {
        const int row = y * TG_DISP_W;
        const bool on = (s_wall_dir > 0) ? (y < rows) : (y >= TG_DISP_H - rows);
        const int v = y + drift_y;

        for (int x = 0; x < TG_DISP_W; x++) {
            if (!on) {
                /* not revealed yet: the plain gradient keeps the sheet calm */
                fb[row + x] = lerp565(0x0A28, 0x2A9A, y, TG_DISP_H - 1);
                continue;
            }
            const int u = x + drift_x;
            const int a1 = s_sin[((u * 2 + v * 3) >> 2) & 255];
            const int a2 = s_sin[((u * 3 - v * 2 + spin) >> 2) & 255];
            const int w = (a1 + a2) >> 1;
            const int phase = ((w >> 3) + spin) & 255;

            int lift = 0;
            for (int b = 0; b < 3; b++) {
                const int ddx = x - bx[b];
                const int ddy = y - by[b];
                const int d2 = ddx * ddx + ddy * ddy;
                if (d2 < blob_r2) {
                    lift += (150 * (blob_r2 - d2)) / blob_r2;
                }
            }

            /* full splash saturation: the panel is small, a dark field reads as
             * "nothing is happening" */
            int bright = 165 + (lift * 90) / 255;
            if (bright > 255) {
                bright = 255;
            }
            uint16_t px = lerp565(0x0000, s_splash_pal[phase], bright, 255);

            /* small orbs that ride the current and disappear; their energy comes from
             * a slow hash so they never repeat in a pattern the eye can catch */
            for (int o = 0; o < WALL_ORBS; o++) {
                const int32_t life = s_orb_life[o];
                if (life <= 0) {
                    continue;
                }
                const int dx = x - s_orb_x[o];
                const int dy = y - s_orb_y[o];
                const int r = s_orb_r[o];
                const int d2 = dx * dx + dy * dy;
                if (d2 < r * r) {
                    /* soft core: brighter in the middle, and fading with age */
                    int a = ((r * r - d2) * 255) / (r * r);
                    a = (a * life) / WALL_ORB_LIFE;
                    if (a > 0) {
                        const uint16_t orb = lerp565(0xFFFF, s_splash_pal[(phase + 96) & 255], 96, 255);
                        px = lerp565(px, orb, a, 255);
                    }
                }
            }
            fb[row + x] = px;
        }
    }
    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
}

/* ------------------------------------------------------------------ home ---- */

/* Link icons in the top-right corner of the clock page: phone (crossed when nothing is paired, with a Bluetooth mark
 * once it is) and a monitor when the computer has been provisioned. Ten pixels per glyph, drawn with rectangles so they
 * stay readable on a 160x80 panel. */
static volatile bool s_link_wifi;

void tg_shell_link_wifi(int up)
{
    const bool u = up != 0;
    if (u == s_link_wifi) {
        return;
    }
    s_link_wifi = u;
    s_redraw = true;
}

static void draw_link_icons_at(int right_x)
{
    /* Flush to the top and right edges: the first version left a margin on both sides and the column looked
     * detached from the corner. Icons stack downwards inside the strip, 9 px wide, 1 px from the edge. */
    const int x = right_x - 9;
    int y = 1;
    tg_disp_fill(x, y, 9, 14, 0xFFFF);
    tg_disp_fill(x + 1, y + 1, 7, 12, 0x0000);
    tg_disp_fill(x + 3, y + 11, 3, 1, 0xFFFF);
    if (s_link_phone) {
        tg_disp_fill(x + 4, y + 3, 1, 7, 0x07E0);
        tg_disp_fill(x + 3, y + 4, 1, 1, 0x07E0);
        tg_disp_fill(x + 5, y + 5, 1, 1, 0x07E0);
        tg_disp_fill(x + 3, y + 7, 1, 1, 0x07E0);
        tg_disp_fill(x + 5, y + 6, 1, 1, 0x07E0);
    } else {
        for (int i = 0; i < 10; i++) {
            tg_disp_fill(x + i, y + 12 - i, 1, 1, 0xF800);
        }
    }
    y += 16;
    if (s_link_pc) {
        tg_disp_fill(x, y, 9, 7, 0xFFFF);
        tg_disp_fill(x + 1, y + 1, 7, 5, 0x0000);
        tg_disp_fill(x + 3, y + 7, 3, 2, 0xFFFF);
        y += 11;
    }
    for (int i = 0; i < 3; i++) {
        const int h = 3 + i * 3;
        tg_disp_fill(x + i * 3, y + 9 - h, 2, h, s_link_wifi ? 0x07E0 : 0x4208);
    }
    if (!s_link_wifi) {
        for (int i = 0; i < 7; i++) {
            tg_disp_fill(x + i, y + 8 - i, 1, 1, 0xF800);
        }
    }
}

static void draw_link_icons(void)
{
    int x = TG_DISP_W - 26;
    const int y = 3;
    /* phone body */
    tg_disp_fill(x, y, 9, 14, 0xFFFF);
    tg_disp_fill(x + 1, y + 1, 7, 12, 0x0000);
    tg_disp_fill(x + 3, y + 11, 3, 1, 0xFFFF);          /* home key */
    if (s_link_phone) {
        /* bluetooth mark inside: two short diagonals and a stem */
        tg_disp_fill(x + 4, y + 3, 1, 7, 0x07E0);
        tg_disp_fill(x + 3, y + 4, 1, 1, 0x07E0);
        tg_disp_fill(x + 5, y + 5, 1, 1, 0x07E0);
        tg_disp_fill(x + 3, y + 7, 1, 1, 0x07E0);
        tg_disp_fill(x + 5, y + 6, 1, 1, 0x07E0);
    } else {
        /* crossed out */
        for (int i = 0; i < 10; i++) {
            tg_disp_fill(x + i, y + 12 - i, 1, 1, 0xF800);
        }
    }
    if (s_link_pc) {
        x -= 13;
        tg_disp_fill(x, y, 11, 8, 0xFFFF);              /* screen */
        tg_disp_fill(x + 1, y + 1, 9, 6, 0x0000);
        tg_disp_fill(x + 4, y + 9, 3, 2, 0xFFFF);       /* stand */
        tg_disp_fill(x + 2, y + 11, 7, 1, 0xFFFF);
    }
    /* wifi: three rising bars, crossed when there is no link */
    x -= 12;
    for (int i = 0; i < 3; i++) {
        const int h = 3 + i * 3;
        tg_disp_fill(x + i * 3, y + 12 - h, 2, h, s_link_wifi ? 0x07E0 : 0x4208);
    }
    if (!s_link_wifi) {
        for (int i = 0; i < 8; i++) {
            tg_disp_fill(x + i, y + 12 - i, 1, 1, 0xF800);
        }
    }
}

/* Shown while the camera picture is being forwarded to the phone: black panel, the clock centred and one small
 * line underneath. Keeping the preview off the panel makes it obvious where the picture is going. */
void tg_shell_draw_forward(void)
{
    tg_disp_fill(0, 0, TG_DISP_W, TG_DISP_H, 0x0000);
    char hm[8];
    uint16_t color = 0xFFFF;
    if (s_time_valid || s_cached_valid) {
        snprintf(hm, sizeof(hm), "%02d:%02d", (int)s_clock_h, (int)s_clock_m);
    } else {
        snprintf(hm, sizeof(hm), "--:--");
        color = 0x8410;
    }
    const int w = tg_disp_text_width(hm, 3);
    tg_disp_text((TG_DISP_W - w) / 2, (TG_DISP_H - 21) / 2 - 8, hm, color, -1, 3);
    const char *note = "已转发给手机";
    const int nw = tg_disp_text_width(note, 1);
    tg_disp_text((TG_DISP_W - nw) / 2, (TG_DISP_H + 21) / 2, note, 0x8C71, -1, 1);
}

static void draw_home(void)
{
    draw_wallpaper();
    if (s_force_wallpaper_only) {
        return;                 /* middle layer of the splash transition */
    }

    /* clock, centred and large, nudged up so the composition feels balanced */
    char hm[8];
    uint16_t color = 0xFFFF;
    if (s_time_valid || s_cached_valid) {
        snprintf(hm, sizeof(hm), "%02d:%02d", (int)s_clock_h, (int)s_clock_m);
    } else {
        snprintf(hm, sizeof(hm), "--:--");
        color = 0x8410;
    }
    const int w = tg_disp_text_width(hm, 3);
    tg_disp_text((TG_DISP_W - w) / 2, (TG_DISP_H - 21) / 2 - 9, hm, color, -1, 3);

    /* top centre: only while the clock has never been corrected */
    if (!s_time_valid) {
        const char *warn = "未校准";
        const int ww = tg_disp_text_width(warn, 1);
        tg_disp_text((TG_DISP_W - ww) / 2, 3, warn, 0x8410, -1, 1);
    }

    /* gesture bar: one clean line, the way phones do it */
    tg_disp_fill((TG_DISP_W - 44) / 2, TG_DISP_H - 6, 44, 3, 0xFFFF);
    /* The banner goes on last: the wallpaper is painted above this point, so drawing here covers it rather
     * than being covered. */
    notify_banner();
}

/* ----------------------------------------------------------------- icons ---- */

static void icon_gear(int cx, int cy, int r)
{
    for (int i = 0; i < 8; i++) {
        const int idx = (i * 3) % 24;
        line(cx + (r * k_cos24[idx]) / 100, cy - (r * k_sin24[idx]) / 100,
             cx + ((r + 5) * k_cos24[idx]) / 100, cy - ((r + 5) * k_sin24[idx]) / 100,
             0xFFFF);
    }
    circle(cx, cy, r, 0xFFFF);
    disc(cx, cy, r / 3, 0xFFFF);
}

static void icon_clock(int cx, int cy, int r)
{
    circle(cx, cy, r, 0xFFFF);
    line(cx, cy, cx, cy - r * 2 / 3, 0xFFFF);
    line(cx, cy, cx + r / 2, cy + r / 3, 0xFFFF);
}

static void icon_chart(int cx, int cy, int r)
{
    line(cx - r, cy + r, cx + r, cy + r, 0xFFFF);
    line(cx - r, cy - r, cx - r, cy + r, 0xFFFF);
    line(cx - r / 2, cy + r / 2, cx - r / 2, cy - r / 3, 0xFFFF);
    line(cx + r / 4, cy + r / 2, cx + r / 4, cy - r + 2, 0xFFFF);
}

static void icon_box(int cx, int cy, int r)
{
    line(cx - r, cy - r, cx + r, cy - r, 0xFFFF);
    line(cx + r, cy - r, cx + r, cy + r, 0xFFFF);
    line(cx + r, cy + r, cx - r, cy + r, 0xFFFF);
    line(cx - r, cy + r, cx - r, cy - r, 0xFFFF);
}

/* The assistant entry: a chat bubble with a tail, the same shape the phone uses for its chat tab. */
static void icon_chat(int cx, int cy, int r)
{
    tg_disp_fill(cx - r, cy - r + 2, r * 2, (r * 3) / 2, 0xFFFF);
    tg_disp_fill(cx - r + 3, cy - r + 2, r * 2 - 6, (r * 3) / 2 - 4, 0x0000);
    tg_disp_fill(cx - r + 2, cy + (r * 3) / 2, r + 2, 2, 0xFFFF);     /* the tail */
    tg_disp_fill(cx - 3, cy - 1, 2, 2, 0xFFFF);
    tg_disp_fill(cx + 1, cy - 1, 2, 2, 0xFFFF);
}


/* 相机：机身 + 镜头 + 取景框 */
/* 整数圆环：避免在每次绘制里用三角函数（这条路径每帧都可能被调用）。 */
static void ring(int cx, int cy, int r, uint16_t color)
{
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        px(cx + x, cy + y, color); px(cx + y, cy + x, color);
        px(cx - y, cy + x, color); px(cx - x, cy + y, color);
        px(cx - x, cy - y, color); px(cx - y, cy - x, color);
        px(cx + y, cy - x, color); px(cx + x, cy - y, color);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

static void icon_camera(int cx, int cy, int r)
{
    const int bw = r * 3 / 2;
    const int bh = r;
    for (int x = -bw; x <= bw; x++) {
        px(cx + x, cy - bh, 0xFFFF);
        px(cx + x, cy + bh, 0xFFFF);
    }
    for (int y = -bh; y <= bh; y++) {
        px(cx - bw, cy + y, 0xFFFF);
        px(cx + bw, cy + y, 0xFFFF);
    }
    /* 取景器凸起 */
    for (int x = -bw / 3; x <= bw / 3; x++) {
        px(cx + x, cy - bh - 2, 0xFFFF);
        px(cx + x, cy - bh - 1, 0xFFFF);
    }
    /* 镜头 */
    ring(cx, cy, r * 5 / 8, 0x07FF);
}

/* 相册：叠起的照片框 + 山与太阳 */
static void icon_gallery(int cx, int cy, int r)
{
    const int w = r, h = r * 3 / 4;
    for (int x = -w; x <= w; x++) {
        px(cx + x, cy - h + 3, 0xFFFF);
        px(cx + x, cy + h, 0xFFFF);
    }
    for (int y = -h + 3; y <= h; y++) {
        px(cx - w, cy + y, 0xFFFF);
        px(cx + w, cy + y, 0xFFFF);
    }
    /* 后一张，错开表示叠放 */
    for (int x = -w + 3; x <= w - 3; x++) {
        px(cx + x + 2, cy - h, 0x7BEF);
    }
    /* 山 */
    for (int i = 0; i <= w - 2; i++) {
        px(cx - w + 2 + i, cy + h - 2 - i / 2, 0x07FF);
    }
    /* 太阳 */
    ring(cx + w / 2, cy - h / 2, 2, 0xFFFF);
}

/* 录音：麦克风 + 波形 */
static void icon_recorder(int cx, int cy, int r)
{
    const int mw = r / 3;
    const int mh = r * 2 / 3;
    for (int y = -mh; y <= mh / 2; y++) {
        px(cx - mw, cy + y, 0xFFFF);
        px(cx + mw, cy + y, 0xFFFF);
    }
    for (int x = -mw; x <= mw; x++) {
        px(cx + x, cy - mh, 0xFFFF);
        px(cx + x, cy + mh / 2, 0xFFFF);
    }
    /* 支架 */
    for (int y = mh / 2; y <= mh; y++) {
        px(cx, cy + y, 0xFFFF);
    }
    for (int x = -mw; x <= mw; x++) {
        px(cx + x, cy + mh, 0xFFFF);
    }
    /* 声波 */
    px(cx + mw + 3, cy, 0x07FF);
    px(cx + mw + 4, cy - 2, 0x07FF);
    px(cx + mw + 4, cy + 2, 0x07FF);
    px(cx + mw + 6, cy - 4, 0x07FF);
    px(cx + mw + 6, cy + 4, 0x07FF);
}

static void draw_icon(const char *id, int cx, int cy)
{
    if (strcmp(id, "assistant") == 0) {
        icon_chat(cx, cy, 12);
    } else if (strcmp(id, "settings") == 0) {
        icon_gear(cx, cy, 13);
    } else if (strcmp(id, "clock") == 0) {
        icon_clock(cx, cy, 15);
    } else if (strcmp(id, "sysinfo") == 0) {
        icon_chart(cx, cy, 14);
    } else if (strcmp(id, "camera") == 0) {
        icon_camera(cx, cy, 11);
    } else if (strcmp(id, "gallery") == 0) {
        icon_gallery(cx, cy, 12);
    } else if (strcmp(id, "recorder") == 0) {
        icon_recorder(cx, cy, 11);
    } else {
        icon_box(cx, cy, 13);
    }
}

/* ------------------------------------------------------------------ menu ---- */

/* One app per page: the name gets room to be readable and the icon can be
 * larger than a 3x2 grid would ever allow. */
/* one menu entry (label above, icon below) translated horizontally */
static void menu_draw_entry(int i, int dx)
{
    if (i < 0 || i >= menu_total()) {
        return;
    }
    const char *label = menu_label(i);
    const int nw = tg_disp_text_width(label, 1);
    tg_disp_text((TG_DISP_W - nw) / 2 + dx, 10, label, 0xFFFF, -1, 1);
    /* A python application may bring its own picture; the built-in entries keep the drawn glyphs, which
     * are cheaper and already match the rest of the interface. This is where the wearer browses, so this
     * is where an icon has to appear. */
    const int py = i - MENU_BUILTIN;
    if (py >= 0 && py < s_app_count && s_app_icon_ok[py]) {
        tg_disp_bitmap_masked(TG_DISP_W / 2 + dx - TG_ICON_PX / 2, 38 - TG_ICON_PX / 2,
                              TG_ICON_PX, TG_ICON_PX, s_app_icon[py], s_app_icon_mask[py]);
    } else {
        draw_icon(menu_id(i), TG_DISP_W / 2 + dx, 38);
    }
}

/* Small chevron with no middle stroke. dir = +1 opens right (a "<"),
 * dir = -1 opens left (a ">"). Sized to sit beside the page indicator. */
static void draw_chevron(int cx, int cy, int dir, uint16_t color)
{
    for (int i = 0; i < 5; i++) {
        const int x = cx + dir * (i * 4 / 5);
        px(x, cy - i, color);
        px(x, cy + i, color);
        px(x + dir, cy - i, color);
        px(x + dir, cy + i, color);
    }
}

/* numeric ids: native entries from 1, python apps from 100 */
static int entry_id(int i)
{
    if (i < MENU_BUILTIN) {
        return 1 + i;
    }
    return 100 + (i - MENU_BUILTIN);
}


/* A new wake word or a new remote question must not be swallowed by the previous turn.
 *
 * Field report: the first question ran, the wearer swiped out, spoke the wake word again, and nothing happened - the
 * assistant was still finishing (speaking) its previous answer and the request was dropped without a word. Ending the
 * old turn first is what the wearer expects when they start talking again. */
static void ai_prepare_new_turn(void)
{
    extern bool tg_ai_busy(void);
    extern void tg_ai_cancel(void);
    if (!tg_ai_busy()) {
        return;
    }
    tg_ai_cancel();
    for (int i = 0; i < 60 && tg_ai_busy(); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    extern void tg_ai_cancel_reset(void);
    tg_ai_cancel_reset();   /* the flag would abort the turn we are about to start */
    ESP_LOGI(TAG, "assistant: previous turn cancelled for the new one");
}

static void assistant_open(void);

static bool entry_is_native(int i)
{
    /* the assistant is a system application written in C: it is a native page like the
     * settings, not container work */
    return i < MENU_BUILTIN;
}

/* Open one entry. Single code path, so a gesture cannot switch a page and start
 * an app at the same time. */
extern void tg_diag_mark(int stage);

static void app_open(int i)
{
    if (i < 0 || i >= menu_total()) {
        return;
    }
    if (s_page_anim_on) {
        ESP_LOGW(TAG, "app_open(%d) refused: a page animation is still running", i);
        return;                       /* one open at a time */
    }
    /* Finish the menu's entry slide before anything is snapshotted.
     *
     * Confirming quickly after a swipe used to hand the transition a half-slid frame, so the wearer saw
     * the previous entry - usually <1/10> - sliding out while the application opened: "打开相机会变回
     * 到第一位". Settling it first costs one frame and makes the snapshot the picture the wearer is
     * actually looking at. */
    if (s_page == PAGE_MENU && s_menu_prev >= 0 && s_menu_prev != s_sel) {
        s_menu_prev = -1;
        render();
    }
    if (entry_is_native(i)) {
        /* Which entry we came from, for every native page as well. This used to be recorded only in the
         * python-application path below, so leaving the camera or the gallery computed the return
         * selection from -1 and the menu jumped back to <1/10> - the wearer's "突然跳到 <1/10>". */
        s_app_slot = i;
        /* Remember when a native page took the screen. The exit gesture has to ignore the hand leaving
         * the sensor right after the opening gesture, exactly as it does for python applications. */
        s_app_enter_us = esp_timer_get_time();
    s_native_armed = false;
        if (i < MENU_BUILTIN && strcmp(menu_id(i), "assistant") == 0) {
            assistant_open();
            return;
        }
        /* Native system applications written in C: they own the screen the same way the
         * assistant does, but with their own page and gesture handling. */
        if (i < MENU_BUILTIN && strcmp(menu_id(i), "camera") == 0) {
            tg_app_open(TG_APP_CAMERA);
            page_anim_begin_zoom(PAGE_CAMERA, 1);
            return;
        }
        if (i < MENU_BUILTIN && strcmp(menu_id(i), "gallery") == 0) {
            tg_app_open(TG_APP_GALLERY);
            page_anim_begin_zoom(PAGE_GALLERY, 1);
            return;
        }
        if (i < MENU_BUILTIN && strcmp(menu_id(i), "recorder") == 0) {
            tg_app_open(TG_APP_RECORDER);
            page_anim_begin_zoom(PAGE_RECORDER, 1);
            return;
        }
        /* Which page this entry is, by id. It used to be "(i == 0) ? PAGE_SETTINGS : PAGE_GUIDE", true
         * when settings was the first entry; it is the fifth now, so settings opened the walkthrough. */
        const char *native_id = menu_id(i);
        const tg_page_t pg = (strcmp(native_id, "settings") == 0) ? PAGE_SETTINGS : PAGE_GUIDE;
        if (pg == PAGE_GUIDE) {
            s_guide_step = 0;
            s_guide_fb = 0;
        } else {
            s_set_sel = 0;
        }
        /* same grow-from-the-centre entrance as a python app */
        page_anim_begin_zoom(pg, 1);
        return;
    }
    const char *id = menu_id(i);
    if (id[0] == 0) {
        return;
    }
    s_app_handover_us = esp_timer_get_time();
    snprintf(s_app_req_pending, sizeof(s_app_req_pending), "%s", id);
    /* a fresh entrance un-revokes: otherwise the host loop sees "app left" on the
     * first frame and quits immediately (that was the second-entry bug) */
    s_app_revoked = false;
    s_back_armed_us = 0;
    s_pending_valid = false;      /* a stale gesture must not cancel the entrance */
    s_app_slot = i;               /* return here when the app is left */
    s_app_enter_us = esp_timer_get_time();
    s_native_armed = false;
    page_anim_begin_zoom(PAGE_APP, 1);
}

static void draw_menu(void)
{
    const int total = menu_total();
    if (total > 0) {
        /* Clamp, never reset.
         *
         * This used to be "s_sel = 0" whenever the selection fell outside the current list. The list is
         * published asynchronously (the Python host adds its applications), so a transiently smaller total
         * silently threw the wearer back to <1/10> - the "突然跳到 <1/10>" that kept coming back. Ending at
         * the last entry keeps them where they were instead of jumping to the far end of the ring. */
        if (s_sel >= total) {
            s_sel = total - 1;
        }
        if (s_sel < 0) {
            s_sel = 0;
        }
    } else {
        s_sel = 0;
    }

    /* A debug freeze is only ever meant for one screenshot; expire it so the UI
     * can never be left stuck by a capture session. */
    if (s_menu_hold >= 0 && (esp_timer_get_time() - s_menu_hold_us) > 3000000) {
        s_menu_hold = -1;
    }
    int64_t progress = s_menu_hold;
    if (progress < 0) {
        progress = (esp_timer_get_time() - s_menu_anim_us) / 1000 * 1000 / MENU_ANIM_MS;
    }
    if (progress > 1000) {
        progress = 1000;
    }
    const bool sliding = (progress < 1000) && (s_menu_prev >= 0) &&
                         (s_menu_prev < total) && (s_menu_prev != s_sel);

    if (sliding) {
        menu_bg_restore();
    } else {
        draw_wallpaper();
        menu_bg_capture();          /* keep a clean background for the next slide */
    }

    /* chrome: clock and page indicator live outside the animated band */
    char hm[8];
    snprintf(hm, sizeof(hm), "%02d:%02d", (int)s_clock_h, (int)s_clock_m);
    tg_disp_text(TG_DISP_W - tg_disp_text_width(hm, 1) - 4, 4, hm, 0xFFFF, -1, 1);

    char pg[32];
    snprintf(pg, sizeof(pg), "<%d/%d>", s_sel + 1, total);
    tg_disp_text((TG_DISP_W - tg_disp_text_width(pg, 1)) / 2, TG_DISP_H - 13, pg, 0xFFFF, -1, 1);

    /* side hints: the arrow the wearer is swiping towards gives a small nudge
     * and springs back, which reads as "there is more this way" */
    int64_t arrow_p = s_menu_hold;
    if (arrow_p < 0) {
        arrow_p = (esp_timer_get_time() - s_arrow_us) / 1000 * 1000 / ARROW_ANIM_MS;
    }
    if (arrow_p > 1000) {
        arrow_p = 1000;
    }
    /* The hint travels 25 px towards the centre and flashes grey -> white ->
     * grey. It is driven by the same progress as the icon, so whenever the icon
     * slides the arrow moves too; the extra window after the slide keeps it
     * visible a little longer.
     *
     * NOTE: keep this scaled in one step. Something like
     *     bump = 4 * p * (1000 - p) / 1000 / 1000;
     * divides twice and truncates to zero for almost every p, which is why the
     * arrow used to sit still while the icon slid. */
    int64_t bump_p = progress;
    if (!sliding) {
        bump_p = arrow_p;      /* tail, so the hint outlives the icon slide */
    }
    int nudge = 0;
    int flash = 0;
    if (bump_p > 0 && bump_p < 1000) {
        const int64_t b = (4 * bump_p * (1000 - bump_p)) / 1000;   /* 0..1000 */
        nudge = (int)(25 * b / 1000);
        flash = (int)(255 * b / 1000);
    }
    const uint16_t arrow_color = lerp565(0x9CF3, 0xFFFF, flash, 255);
    const int left_dx = (s_menu_dir > 0) ? nudge : 0;      /* swiping right: left arrow follows */
    const int right_dx = (s_menu_dir < 0) ? -nudge : 0;
    const int arrow_y = TG_DISP_H - 9;      /* on the indicator line, not mid-screen */
    draw_chevron(9 + left_dx, arrow_y, 1, arrow_color);
    draw_chevron(TG_DISP_W - 10 + right_dx, arrow_y, -1, arrow_color);

    if (!sliding) {
        menu_draw_entry(s_sel, 0);
        return;
    }

    /* The wearer swiped in direction s_menu_dir: the current entry leaves that
     * way while the next one arrives from the opposite side, both at the same
     * speed (same easing), so the pair sweeps across the screen together. */
    const int rem = 1000 - progress;
    const int eased = 1000 - (rem * rem) / 1000;          /* ease-out */
    const int out_dx = s_menu_dir * (TG_DISP_W * eased) / 1000;
    const int in_dx = -s_menu_dir * (TG_DISP_W * (1000 - eased)) / 1000;

    menu_draw_entry(s_menu_prev, out_dx);
    menu_draw_entry(s_sel, in_dx);
}

/* -------------------------------------------------------------- settings ---- */

/* small right-pointing triangle used as the settings cursor */
static void tri_right(int x, int y, uint16_t color)
{
    for (int i = 0; i < 7; i++) {
        const int w = (i < 4) ? (i + 1) : (7 - i);
        tg_disp_fill(x, y + i, w, 1, color);
    }
}

#define SET_ITEMS 8

/* Application manager: one row per installed app, in number order. The number is
 * the identity; the label is only what the wearer reads. */
static int s_apps_sel;


/* ------------------------------------------------------------- assistant */
/* The assistant owns the whole panel, so the reply gets seven 8 px lines under the bar
 * instead of four cramped ones, and it scrolls to keep the newest text visible. */
#define AI_TEXT_LINES 80   /* the whole session stays readable */
#define AI_LINE_CHARS 48   /* bytes: a CJK glyph is three */
#define AI_VIEW_LINES 4
#define AI_LINE_H     13
#define AI_VISIBLE_H  (TG_DISP_H - AI_TEXT_TOP)   /* 12 px glyphs need 13 px of leading */
#define AI_LINE_PX    156   /* 160 minus a 4 px right margin */
#define AI_CJK_PX     13
#define AI_ASCII_PX   6
#define AI_TEXT_TOP   15

/* Cross-task page changes. Only the shell task may touch the framebuffer: page_anim_begin()
 * renders the destination page and copies frames, and calling it from the VM or HTTP task
 * raced the shell's own drawing - that race was a reproducible Load access fault. */
static volatile bool s_page_req_on;
static volatile tg_page_t s_page_req;
static volatile bool s_ai_page_req;
/* 进入菜单后挂起一次唤醒引擎重置：等助手空闲时执行，避免在回合中途拆掉音频与模型。 */
static volatile bool s_sr_reset_pending;
/* Leaving the assistant is armed, not timed - the same rule the native pages use: the gesture that
 * opened the page (or the hand withdrawing right after it) can never close it, any other gesture arms
 * it, and then one exit gesture leaves. */
static bool s_ai_armed;
static int64_t s_ai_open_us;   /* when the assistant page appeared */
static volatile int s_ai_state;                 /* 0 sleep 1 listen 2 think 3 speak */
static volatile int s_ai_level;
static volatile bool s_ai_abort;
static volatile int s_wake_hits;     /* how many times the word was accepted */
static volatile int s_wake_hit_score;   /* 0..1000 of the accepted probe */
static volatile int s_wake_hit_rms;
static volatile int s_wake_floor_rms = 200;
static volatile int s_wake_probes;   /* how many probes actually ran */
static volatile int64_t s_wake_last_us;
static int64_t s_ai_esc_us;   /* first escape press, for the two-press rule */
static volatile bool s_ai_active;   /* a turn is running, possibly off screen */
static volatile tg_page_t s_ai_return_page = PAGE_HOME;
static volatile bool s_ai_return_valid;   /* where to go back to */        /* the wearer left the assistant */                 /* 0..100, drives the bar */
static char s_ai_text[AI_TEXT_LINES][AI_LINE_CHARS + 1];
static int s_ai_lines;
static volatile float s_ai_scroll_target = -1;   /* set when new text arrives: glide to bottom */
static volatile float s_ai_scroll_y;         /* top of the window, in text pixels */
static volatile bool s_ai_auto_scroll = true; /* drift up while there is more text */
static volatile int64_t s_ai_scroll_hold_us;  /* set by a gesture, pauses the drift */   /* glide offset while a new line arrives */

/* Ask the transcript to move so that this line is at the top of the window. A negative line means
 * the bottom of the text. The glide is the fast ease-out one; the slow automatic drift resumes
 * afterwards, which is what lets the wearer read an answer from its first line instead of being
 * dropped at the end of it. */
void tg_shell_ai_scroll_to_line(int line)
{
    if (line < 0) {
        s_ai_scroll_target = 1e9f;
    } else {
        s_ai_scroll_target = (float)line * AI_LINE_H;
    }
    s_ai_auto_scroll = true;
    s_ai_scroll_hold_us = 0;
    s_redraw = true;
}

/* Break the reply into fixed-width lines. The panel has no proportional font, so a
 * character count is an honest wrap. */
static void ai_set_text(const char *text)
{
    s_ai_lines = 0;
    for (int i = 0; i < AI_TEXT_LINES; i++) {
        s_ai_text[i][0] = 0;
    }
    if (text == NULL) {
        return;
    }

    /* Wrap on the pixel width the panel actually has. Counting characters instead put
     * more than twelve CJK glyphs on a line and the rest ran off the right edge. */
    int line = 0, n = 0, px = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p != 0 && line < AI_TEXT_LINES) {
        int len = 1;
        if ((*p & 0xE0) == 0xC0) {
            len = 2;
        } else if ((*p & 0xF0) == 0xE0) {
            len = 3;
        } else if ((*p & 0xF8) == 0xF0) {
            len = 4;
        }
        if (*p == '\n') {
            s_ai_text[line][n] = 0;
            line++;
            n = 0;
            px = 0;
            p++;
            continue;
        }
        const int w = (len == 1) ? AI_ASCII_PX : AI_CJK_PX;
        if (px + w > AI_LINE_PX) {
            s_ai_text[line][n] = 0;
            line++;
            n = 0;
            px = 0;
            if (line >= AI_TEXT_LINES) {
                break;
            }
        }
        if (n + len < AI_LINE_CHARS) {
            for (int k = 0; k < len && p[k] != 0; k++) {
                s_ai_text[line][n++] = (char)p[k];
            }
        }
        px += w;
        p += len;
    }
    if (line < AI_TEXT_LINES && n > 0) {
        s_ai_text[line][n] = 0;
        line++;
    }
    s_ai_lines = line;
    s_ai_auto_scroll = true;
    /* Keep the reader's place. This used to jump to the tail on every update, so a streaming
     * answer could not be read at all: the words appeared and were scrolled away in the same
     * frame. The view now stays where the wearer left it and the slow auto-scroll below
     * follows the text at about a line every three seconds; a new answer that starts above
     * the window is pulled back into view, which is the one case where the view must move. */
    const float tail = (float)(s_ai_lines * AI_LINE_H - AI_VISIBLE_H);
    if (s_ai_scroll_y > tail) {
        s_ai_scroll_y = tail > 0 ? tail : 0;
    }
    if (s_ai_lines * AI_LINE_H <= AI_VISIBLE_H) {
        s_ai_scroll_y = 0;             /* everything fits: no scrolling at all */
    }
    s_ai_scroll_hold_us = 0;
}

/* The bar: a horizontal glow whose length and brightness follow the level, with a
 * travelling highlight so it reads as "alive" even at a constant level. */
static void draw_ai_bar(int y)
{
    const int cx = TG_DISP_W / 2;
    const int max_w = TG_DISP_W - 24;
    int w = max_w * (20 + s_ai_level * 80 / 100) / 100;
    if (w < 16) {
        w = 16;
    }
    const int x0 = cx - w / 2;
    const uint16_t core = (s_ai_state == 2) ? 0x2C9F : 0x07FF;   /* cyan / blue */
    const uint16_t halo = (s_ai_state == 2) ? 0x14B6 : 0x04B0;

    /* soft halo: three passes, widest and dimmest first */
    tg_disp_fill(x0 - 2, y - 2, w + 4, 7, halo);
    tg_disp_fill(x0, y, w, 3, core);

    /* travelling spark, one every ~1.2 s */
    const int64_t now = esp_timer_get_time();
    const int phase = (int)((now / 12000) % 100);
    const int spark_x = x0 + (w * phase) / 100;
    tg_disp_fill(spark_x, y - 1, 3, 5, 0xFFFF);

    /* ends fade out: two dark columns at each side */
    tg_disp_fill(x0 - 1, y - 1, 1, 5, 0x0000);
    tg_disp_fill(x0 + w, y - 1, 1, 5, 0x0000);
}


/* ---------------------------------------------------------- liquid light orb */
static void fill_circle(int cx, int cy, int r, uint16_t color)
{
    if (r <= 0) {
        return;
    }
    const int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        const int y = cy + dy;
        if (y < 0 || y >= TG_DISP_H) {
            continue;
        }
        const int w = (int)sqrtf((float)(r2 - dy * dy));
        tg_disp_fill(cx - w, y, 2 * w + 1, 1, color);
    }
}

/* A Siri-like blob: four lobes drifting around a centre, each drawn as three
 * concentric discs so it reads as a glowing liquid rather than a flat circle. The
 * radius follows the input level, which is what makes it feel alive while listening. */
static void draw_ai_orb(int cx, int cy, int base_r, int level, int64_t now_us)
{
    static const uint16_t core[3] = { 0x04B0, 0x07FF, 0xBFFF };   /* dim, cyan, near white */
    const int t = (int)((now_us / 3000) & 0xFFFF);                 /* slow rotation */
    const int breathe = base_r * (12 + (level * 18) / 100) / 40;   /* +0..+45 % by level */
    const int r0 = base_r + breathe;

    for (int i = 0; i < 4; i++) {
        /* each lobe trails the previous one by a quarter turn, and its own wobble keeps
         * the outline from looking like a rigid ring */
        const float a = (float)t * 0.012f + (float)i * 1.5708f;
        const int wob = (int)(sinf((float)(t + i * 40) * 0.03f) * r0 * 0.18f);
        const int bx = cx + (int)(cosf(a) * (float)r0 * 0.55f);
        const int by = cy + (int)(sinf(a) * (float)r0 * 0.42f);
        int br = r0 * 72 / 100 + wob;
        if (br < 3) {
            br = 3;
        }
        for (int k = 2; k >= 0; k--) {
            const int rr = br * (46 + k * 27) / 100;   /* 46, 73, 100 % */
            fill_circle(bx, by, rr, core[k]);
        }
    }
    /* hot centre, small and bright, so the middle never turns into a dark hole */
    fill_circle(cx, cy, base_r / 3 + 1, 0xFFFF);
}

/* Open the assistant as a native page: remember where to come back to, show the page,
 * and let the C assistant start its turn. */
static void assistant_open(void)
{
    extern bool tg_ai_config_ready(void);
    if (!tg_ai_config_ready()) {
        ESP_LOGW(TAG, "assistant: no AI configuration after a reload attempt");
        toast_show("请在手机 APP 设置 AI", 4000);
    }
    s_ai_return_page = (s_page == PAGE_APP || s_page == PAGE_SPLASH ||
                        s_page == PAGE_ASSISTANT) ? PAGE_MENU : s_page;
    s_page = PAGE_ASSISTANT;
    s_ai_state = 1;
    s_ai_scroll_y = 1e9f;          /* clamp to the bottom on the next frame */
    s_ai_scroll_target = -1;
    s_ai_auto_scroll = true;
    s_ai_scroll_hold_us = 0;
    s_redraw = true;
    ai_prepare_new_turn();
    tg_ai_start();
}

/* Live input level for the orb, pushed from the assistant while recording. */
void tg_shell_ai_level(int level)
{
    if (level < 0) {
        level = 0;
    } else if (level > 100) {
        level = 100;
    }
    s_ai_level = level;
}

/* Called by tg_assistant (C): the assistant owns the conversation, the shell owns the
 * page. The text is re-wrapped only when it actually changed. */
void tg_shell_ai_update(int state, const char *text)
{
    /* No implicit scroll here. Streaming an answer calls this on every chunk, and forcing the
     * bottom each time meant the wearer saw the end of the answer and never its beginning; the
     * assistant asks for a position explicitly when the wearer speaks and when an answer starts. */
    static uint32_t last_ver = 0xFFFFFFFF;
    if (state >= 0) {
        s_ai_state = state;
    }
    const uint32_t ver = tg_ai_text_version();
    if (text != NULL && ver != last_ver) {
        last_ver = ver;
        ai_set_text(text);
    }
    if (!tg_ai_running()) {
        return;                  /* a stale update must not pin the page open */
    }
    if (s_page != PAGE_ASSISTANT) {
        /* An application that a tool just opened keeps the screen.
         *
         * Every streamed chunk of the answer calls this function, and each call used to request the
         * assistant page again - so the application opened by open_app was revoked a moment later
         * ("host: badplayer left by the shell") and the wearer saw the title flash and disappear.
         * The assistant still owns the audio; it just does not own the screen once it has handed it
         * to an application. */
        if (s_page != PAGE_APP) {
            s_ai_page_req = true;
        }
    }
    s_redraw = true;
}

/* The assistant is finished with the screen: go back to where the wearer was. */
void tg_shell_ai_close(void)
{
    if (s_page == PAGE_ASSISTANT) {
        s_page = s_ai_return_page;
        s_sel = 0;
        s_redraw = true;
    }
}


/* ---- assistant chrome ---------------------------------------------------------------
 *
 * Pure drawing: the phone app's dark app bar at the top of the glasses, and a bubble behind each line of
 * the conversation so the two speakers are told apart by shape as well as by colour.
 */

/* ---- assistant motion ---------------------------------------------------------------
 *
 * Purely visual. The orb has a position and a radius that can be interpolated, the wallpaper fades in
 * once when the page is entered, and the newest line of text pops into place. Nothing here decides what
 * the assistant does - only where its pieces are while it does it.
 */
static float s_ai_orb_x = 80.0f, s_ai_orb_y = 46.0f, s_ai_orb_r = 13.0f;
static float s_mv_from_x, s_mv_from_y, s_mv_from_r, s_mv_to_x, s_mv_to_y, s_mv_to_r;
static float s_mv_t = 1.0f;               /* 1 = settled */
static int64_t s_mv_start;
static int s_mv_ms;
static float s_wake_t = 1.0f;
static int64_t s_wake_start;
static int s_wake_ms;
static int s_ai_drawn_lines;              /* how many lines the last frame drew */
static int64_t s_line_start;
static int s_line_ms;

static float ease_out_cubic(float t)
{
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

static float ease_in_out(float t)
{
    /* cubic in-out, written with multiplications: powf is not worth it here */
    if (t < 0.5f) {
        return 4.0f * t * t * t;
    }
    const float u = -2.0f * t + 2.0f;
    return 1.0f - (u * u * u) * 0.5f;
}

static float ease_out_back(float t)
{
    /* overshoots a little, then settles: the orb "springs" out */
    const float c1 = 1.70158f;
    const float c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

static float lerp_f(float a, float b, float t)
{
    return a + (b - a) * t;
}

/* Start the wake animation: the orb grows from the centre, the wallpaper fades in. */
static void ai_wake_begin(void)
{
    /* Deliberately does NOT cancel a running turn: this runs whenever the assistant page appears, including the moment
     * a wake word opens it, and cancelling here killed the listening that had just started - "the wake word does not
     * listen any more". Only an explicit new question (tg_ai_ask / assistant_open) ends the previous turn. */
    s_ai_armed = false;                  /* a fresh visit: exit is disarmed until the wearer moves */
        s_ai_open_us = esp_timer_get_time();
    s_wake_start = esp_timer_get_time();
    s_wake_ms = 420;
    s_wake_t = 0.0f;
    s_ai_orb_x = TG_DISP_W / 2.0f;
    s_ai_orb_y = TG_DISP_H / 2.0f + 6.0f;
    s_ai_orb_r = 1.0f;
    s_mv_t = 1.0f;                        /* no travel: the orb is starting centred anyway */
    /* Text left over from the previous visit is already on screen. Counting it as new would send the
     * orb to the header badge the instant the page opened again. */
    s_ai_drawn_lines = s_ai_lines;
    s_redraw = true;
}

/* Send the orb to the header badge, from wherever it currently is. */
static void ai_orb_to_badge(void)
{
    if (s_mv_t < 1.0f) {
        return;
    }
    s_mv_from_x = s_ai_orb_x;
    s_mv_from_y = s_ai_orb_y;
    s_mv_from_r = s_ai_orb_r;
    s_mv_to_x = 6.0f;
    s_mv_to_y = 5.0f;
    s_mv_to_r = 5.0f;
    s_mv_start = esp_timer_get_time();
    s_mv_ms = 460;
    s_mv_t = 0.0f;
    s_redraw = true;
}

/* Advance the animations; returns true while anything is still moving. */
static bool ai_motion_step(void)
{
    bool moving = false;
    const int64_t now = esp_timer_get_time();

    if (s_wake_t < 1.0f) {
        float t = (float)(now - s_wake_start) / (float)(s_wake_ms * 1000);
        if (t >= 1.0f) {
            t = 1.0f;
        }
        s_wake_t = t;
        /* the orb springs out of nothing, then keeps a slow breath from draw_ai_orb itself */
        s_ai_orb_r = 13.0f * (0.15f + 0.85f * ease_out_back(t));
        moving = true;
    }
    if (s_mv_t < 1.0f) {
        float t = (float)(now - s_mv_start) / (float)(s_mv_ms * 1000);
        if (t >= 1.0f) {
            t = 1.0f;
        }
        s_mv_t = t;
        const float e = ease_in_out(t);
        s_ai_orb_x = lerp_f(s_mv_from_x, s_mv_to_x, e);
        s_ai_orb_y = lerp_f(s_mv_from_y, s_mv_to_y, e);
        s_ai_orb_r = lerp_f(s_mv_from_r, s_mv_to_r, e);
        moving = true;
    }
    if (s_line_start != 0) {
        const float t = (float)(now - s_line_start) / (float)(s_line_ms * 1000);
        if (t >= 1.0f) {
            s_line_start = 0;
        }
        moving = true;
    }
    return moving;
}

/* How far a line still has to rise into place, and how dark it still is (0 = settled). */
static float ai_line_rise(void)
{
    if (s_line_start == 0) {
        return 0.0f;
    }
    float t = (float)(esp_timer_get_time() - s_line_start) / (float)(s_line_ms * 1000);
    if (t > 1.0f) {
        t = 1.0f;
    }
    return (1.0f - ease_out_cubic(t)) * 7.0f;
}

static uint16_t ai_fade_colour(uint16_t c, float t)
{
    if (t >= 1.0f) {
        return c;
    }
    const int r = ((c >> 11) & 0x1F), g = ((c >> 5) & 0x3F), b = (c & 0x1F);
    const int r2 = (int)(r * t), g2 = (int)(g * t), b2 = (int)(b * t);
    return (uint16_t)((r2 << 11) | (g2 << 5) | b2);
}

static void ai_header(const char *status)
{
    const float k = (s_wake_t < 1.0f) ? ease_out_cubic(s_wake_t) : 1.0f;
    tg_disp_fill(0, 0, TG_DISP_W, 11, ai_fade_colour(0x1082, k));   /* the app bar */
    tg_disp_fill(0, 11, TG_DISP_W, 1, ai_fade_colour(0x2104, k));   /* hairline under it */
    tg_disp_text(13, 2, "TG HELPER", 0xFFFF, -1, 1);
    if (status != NULL && status[0] != 0) {
        const int w = tg_disp_text_width(status, 1);
        tg_disp_text(TG_DISP_W - w - 3, 2, status, 0x8410, -1, 1);
    }
}

static uint16_t ai_bubble_colour(const char *line)
{
    if (strncmp(line, "你：", 6) == 0) {
        return 0x3A49;                       /* what the wearer said: warmer, a little lighter */
    }
    if (strncmp(line, "[拍照工具调用成功", 25) == 0) {
        return 0x0320;
    }
    if (strncmp(line, "[拍照工具调用失败", 25) == 0) {
        return 0x3000;
    }
    return 0x2104;                           /* TG HELPER: the quiet dark grey of the phone's bubbles */
}

/* The text without its speaker prefix; the bubble already says who is speaking. */
static const char *ai_body(const char *line)
{
    if (strncmp(line, "你：", 6) == 0) {
        return line + 6;
    }
    if (strncmp(line, "AI：", 5) == 0) {
        return line + 5;
    }
    if (strncmp(line, "工具：", 9) == 0) {
        return line + 9;
    }
    return line;
}

static void ai_bubble_line(int y, const char *line, uint16_t fg)
{
    const bool mine = strncmp(line, "你：", 6) == 0;
    const char *body = ai_body(line);
    int w = tg_disp_text_width(body, 1);
    if (w > TG_DISP_W - 12) {
        w = TG_DISP_W - 12;
    }
    const int bh = AI_LINE_H - 4;
    const int by = y - 1;
    int bx = 3;
    int tx = 5;
    if (mine) {
        bx = TG_DISP_W - w - 7;
        tx = bx + 2;
    }
    tg_disp_fill(bx, by, w + 4, bh, ai_bubble_colour(line));
    tg_disp_text(tx, y, body, fg, -1, 1);
}

static void draw_assistant(void)
{
    /* The page fades up out of black on entry instead of cutting to it: surface, header band and all.
     * The wallpaper is not drawn here at all - a dark conversation surface is what the phone shows, and
     * painting a wallpaper only to cover it made the fade invisible. */
    const float wake_k = (s_wake_t < 1.0f) ? ease_out_cubic(s_wake_t) : 1.0f;
    tg_disp_fill(0, 0, TG_DISP_W, TG_DISP_H, ai_fade_colour(0x0841, wake_k));
    if (s_wake_t < 1.0f) {
        s_redraw = true;
    }



    const char *label = "待机";
    if (s_ai_state == 1) {
        label = "聆听中…";
    } else if (s_ai_state == 2) {
        label = "思考中…";
    } else if (s_ai_state == 3) {
        label = "正在回答";
    } else if (s_ai_state == 4) {
        label = "正在工作…";
    }

    const int64_t now = esp_timer_get_time();
    if (s_ai_lines == 0) {
        /* nothing to read yet: the orb owns the panel */
        ai_header(label);
        draw_ai_orb((int)s_ai_orb_x, (int)s_ai_orb_y, (int)s_ai_orb_r, s_ai_level, now);
        if (ai_motion_step()) {
            s_redraw = true;
        }
        return;
    }

    /* a reply is on screen: the header carries the state, and the orb has travelled into its badge */
    ai_header(label);
    /* Text on screen means the orb belongs in the header badge, not in the middle of the conversation.
     * This also covers arriving on a page that already has text: the wake animation puts the orb in the
     * centre, and without this it would sit on top of the words. */
    if (s_ai_lines > 0 && s_wake_t >= 1.0f && s_mv_t >= 1.0f && s_ai_orb_r > 6.0f) {
        ai_orb_to_badge();
    }
    if (s_ai_lines > s_ai_drawn_lines) {
        /* a new line arrived: it pops in, and the orb heads for the badge the first time text appears */
        s_ai_drawn_lines = s_ai_lines;
        s_line_start = esp_timer_get_time();
        s_line_ms = 200;
        if (s_mv_t >= 1.0f && s_ai_orb_r > 6.0f) {
            ai_orb_to_badge();
        }
    }
    draw_ai_orb((int)s_ai_orb_x, (int)s_ai_orb_y, (int)s_ai_orb_r, s_ai_level, now);
    if (ai_motion_step()) {
        s_redraw = true;
    }

    /* the reply scrolls as one continuous column: it drifts up at about one line per
     * second once it no longer fits, so the reader can follow it without touching
     * anything, and an up/down gesture takes over for four seconds */
    const int total_h = s_ai_lines * AI_LINE_H;
    float max_scroll = (float)(total_h - AI_VISIBLE_H);
    if (max_scroll < 0) {
        max_scroll = 0;
    }
    if (!s_ai_auto_scroll && s_ai_scroll_hold_us != 0 &&
        esp_timer_get_time() > s_ai_scroll_hold_us) {
        s_ai_auto_scroll = true;         /* resume following the text */
    }
    if (s_ai_scroll_target >= 0) {
        /* New text arrived (or a new session started): go to the bottom quickly and with an
         * ease-out, instead of the slow drift the reader uses while following the answer. */
        const float remain = s_ai_scroll_target - s_ai_scroll_y;
        if (remain <= 0.5f) {
            s_ai_scroll_y = s_ai_scroll_target;
            s_ai_scroll_target = -1;
        } else {
            float step = remain * 0.45f;   /* non-linear: fast first, then settling */
            if (step < 4.0f) {
                step = 4.0f;
            }
            s_ai_scroll_y += step;
            if (s_ai_scroll_y > max_scroll) {
                s_ai_scroll_y = max_scroll;
            }
        }
        s_redraw = true;
    } else if (s_ai_auto_scroll && s_ai_scroll_y < max_scroll) {
        s_ai_scroll_y += 0.18f;          /* ~4.5 px/s: a line lasts about three seconds, which is\n                                          * what it takes to read twelve characters */
        if (s_ai_scroll_y > max_scroll) {
            s_ai_scroll_y = max_scroll;
        }
        s_redraw = true;
    }
    if (s_ai_scroll_y < 0) {
        s_ai_scroll_y = 0;
    }
    if (s_ai_scroll_y > max_scroll) {
        s_ai_scroll_y = max_scroll;
    }

    const int first = (int)(s_ai_scroll_y / AI_LINE_H);
    const int off = (int)s_ai_scroll_y % AI_LINE_H;
    /* Two colours so the wearer can tell the two speakers apart at a glance: the lines
     * that start a message carry the prefix and pick the colour, the wrapped lines that
     * follow keep it. */
    uint16_t colour = 0xFFFF;              /* both speakers are white */
    if (first > 0) {
        for (int k = 0; k < first; k++) {
            if (strncmp(s_ai_text[k], "你：", 6) == 0) {
                colour = 0xFFFF;
            } else if (strncmp(s_ai_text[k], "工具：", 9) == 0) {
                colour = 0xFFFF;      /* progress line: white like everything else */
            } else if (strncmp(s_ai_text[k], "[拍照工具调用成功", 25) == 0) {
                colour = 0x07E0;      /* tool succeeded: green */
            } else if (strncmp(s_ai_text[k], "[拍照工具调用失败", 25) == 0) {
                colour = 0xF800;      /* tool failed: red */
            } else if (strncmp(s_ai_text[k], "AI：", 5) == 0) {
                colour = 0xFFFF;
            }
        }
    }
    for (int i = 0; i <= AI_VIEW_LINES; i++) {
        const int idx = first + i;
        if (idx >= s_ai_lines || s_ai_text[idx][0] == 0) {
            continue;
        }
        bool new_message = false;
        if (strncmp(s_ai_text[idx], "你：", 6) == 0) {
            colour = 0xFFFF;               /* white */
            new_message = true;
        } else if (strncmp(s_ai_text[idx], "工具：", 9) == 0) {
            colour = 0xFFFF;           /* tool progress: white, body stays readable */
        } else if (strncmp(s_ai_text[idx], "[拍照工具调用成功", 25) == 0) {
            colour = 0x07E0;           /* tool succeeded: green */
        } else if (strncmp(s_ai_text[idx], "[拍照工具调用失败", 25) == 0) {
            colour = 0xF800;           /* tool failed: red */
        } else if (strncmp(s_ai_text[idx], "AI：", 5) == 0) {
            colour = 0xFFFF;               /* white */
            new_message = true;
        }
        const int y = AI_TEXT_TOP + i * AI_LINE_H - off;
        if (y < AI_TEXT_TOP) {
            continue;                    /* partially scrolled past the top */
        }
        if (y + AI_LINE_H > TG_DISP_H + 4) {
            break;
        }
        /* The thin cyan rule that used to separate messages is gone: now that every line sits in its own
         * bubble the rule cut straight through the bubble above it and read as a drawing fault. The
         * bubbles already say who is talking. */
        (void)new_message;
        if (idx == s_ai_lines - 1) {
            const float rise = ai_line_rise();
            const float t = (s_line_start == 0) ? 1.0f
                            : 1.0f - rise / 7.0f;
            ai_bubble_line(y - (int)rise, s_ai_text[idx], ai_fade_colour(colour, 0.35f + 0.65f * t));
        } else {
            ai_bubble_line(y, s_ai_text[idx], colour);
        }
    }
}

static void draw_apps(void)
{
    draw_wallpaper();
    tg_disp_text(4, 2, "应用管理", 0xFFFF, -1, 1);

    if (s_app_count == 0) {
        tg_disp_text(6, 30, "没有安装应用", 0x8410, -1, 1);
        tg_disp_text(4, TG_DISP_H - 12, "右滑 返回", 0x8410, -1, 1);
        return;
    }
    if (s_apps_sel >= s_app_count) {
        s_apps_sel = 0;
    }

    const int top = 12;
    const int row_h = 16;              /* 16 px icons fit, and three rows are visible */
    const int bottom = TG_DISP_H - 16;
    const int visible = (bottom - top) / row_h;
    int first = 0;
    if (s_app_count > visible) {
        first = s_apps_sel - visible + 1;
        const int max_first = s_app_count - visible;
        if (first < 0) {
            first = 0;
        }
        if (first > max_first) {
            first = max_first;
        }
    }
    const int last = (first + visible < s_app_count) ? first + visible : s_app_count;

    char line[40];
    for (int i = first; i < last; i++) {
        const int y = top + (i - first) * row_h;
        const bool sel = (i == s_apps_sel);
        if (sel) {
            tg_disp_fill(0, y - 2, TG_DISP_W - 5, row_h - 2, 0x2A69);
        }
        int text_x = 10;
        if (s_app_icon_ok[i]) {
            /* half size here: the row is 16 px tall */
            tg_disp_bitmap_masked_shrunk(1, y - 1, TG_ICON_PX, TG_ICON_PX, 2,
                                         s_app_icon[i], s_app_icon_mask[i]);
            text_x = 1 + TG_ICON_PX / 2 + 3;
            if (sel) {
                tri_right(TG_DISP_W - 8, y + 3, 0xFFFF);
            }
        } else if (sel) {
            tri_right(2, y + 1, 0xFFFF);
        }
        /* number first: the identity, not the name */
        if (s_app_ver[i][0] != 0) {
            snprintf(line, sizeof(line), "%d %s v%s", 100 + i, s_app_label[i], s_app_ver[i]);
        } else {
            snprintf(line, sizeof(line), "%d %s", 100 + i, s_app_label[i]);
        }
        tg_disp_text(text_x, y, line, sel ? 0xFFFF : 0x9CF3, -1, 1);
    }

    if (s_app_count > visible) {
        const int track_x = TG_DISP_W - 3;
        const int track_h = bottom - top;
        int thumb_h = track_h * visible / s_app_count;
        if (thumb_h < 9) {
            thumb_h = 9;
        }
        const int span = s_app_count - visible;
        const int thumb_y = top + (track_h - thumb_h) * first / (span > 0 ? span : 1);
        tg_disp_fill(track_x, top, 2, track_h, 0x4208);
        tg_disp_fill(track_x, thumb_y, 2, thumb_h, 0xFFFF);
    }

    tg_disp_text(4, TG_DISP_H - 12, "上下 选择   右滑 返回", 0x8410, -1, 1);
}

/* Notification centre: newest first, one entry per row, selection marked. */
static void draw_notify(void)
{
    /* Wallpaper on the left, fading to black towards the right where the list sits. The panel has no alpha channel,
     * so the gradient is dithered: the density of black pixels rises with x, which reads as a darkening veil. */
    draw_wallpaper();
    /* Real veil, not dithering: scale every channel down as x grows, so the wallpaper fades smoothly into black
     * where the list sits. Dithering produced scan lines, which on a panel this small reads as a defect. */
    {
        uint16_t *fb = (uint16_t *)tg_disp_fb();
        if (fb != NULL) {
            for (int x = 0; x < TG_DISP_W; x++) {
                const int keep = 1000 - (x * 700) / TG_DISP_W;    /* 100% at the left edge, 30% at the right */
                for (int y = 0; y < TG_DISP_H; y++) {
                    const uint16_t v = fb[y * TG_DISP_W + x];
                    const uint32_t r = ((v >> 11) & 0x1F) * keep / 1000;
                    const uint32_t g2 = ((v >> 5) & 0x3F) * keep / 1000;
                    const uint32_t b = (v & 0x1F) * keep / 1000;
                    fb[y * TG_DISP_W + x] = (uint16_t)((r << 11) | (g2 << 5) | b);
                }
            }
            tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
        }
    }
    tg_disp_text(4, 2, "通知中心", 0xFFFF, -1, 1);
    /* Right hand icon column: every status mark lives here now - phone, computer, wifi - with the position in the
     * list under them. The clock page keeps its face clean. */
    {
        const int col_x = TG_DISP_W - 12;
        tg_disp_fill(col_x - 1, 0, 1, TG_DISP_H, 0x3186);   /* divider */
        draw_link_icons_at(TG_DISP_W - 1);
        if (s_note_count > 0) {
            char idx[16];
            snprintf(idx, sizeof(idx), "%d", s_note_sel + 1);
            tg_disp_text(col_x - 3, TG_DISP_H - 14, idx, 0xFFFF, -1, 1);
        }
    }
    if (s_note_count == 0) {
        tg_disp_text(4, 34, "暂无通知", 0x8C71, -1, 1);
        tg_disp_text(4, TG_DISP_H - 13, "右滑返回", 0xC618, -1, 1);
        return;
    }
    if (s_note_sel >= s_note_count) {
        s_note_sel = 0;
    }
    if (s_note_del_idx >= 0) {
        const int age = (int)((esp_timer_get_time() - s_note_del_us) / 1000);
        if (age >= 150) {
            note_delete(s_note_del_idx);
            s_note_del_idx = -1;
            s_redraw = true;
        } else {
            /* wipe the strip and redraw it shifted left by however far the animation has come */
            const int shift = (60 * age) / 150;
            tg_disp_fill(0, 16, TG_DISP_W - 20, TG_DISP_H - 30, 0x0000);
            for (int i = 0; i < s_note_count; i++) {
                if (i >= 3) {
                    break;
                }
                const int y = 16 + i * 13;
                if (i == s_note_del_idx) {
                    if (shift < TG_DISP_W - 20) {
                        tg_disp_text(4 - shift, y, s_note_lines[i], 0x8410, -1, 1);
                    }
                    continue;
                }
                tg_disp_text(4, y, s_note_lines[i], (i == s_note_sel) ? 0xFFFF : 0xC618, -1, 1);
            }
            s_redraw = true;
            return;
        }
    }
    const int top = 16;
    const int row_h = 13;
    const int rows = (TG_DISP_H - top - 14) / row_h;
    const int list_w = TG_DISP_W - 20;      /* keep clear of the icon column on the right */
    int first = 0;
    if (s_note_sel >= rows) {
        first = s_note_sel - rows + 1;
    }
    for (int i = first; i < s_note_count && (i - first) < rows; i++) {
        const int y = top + (i - first) * row_h;
        const bool sel = (i == s_note_sel);
        if (sel) {
            tg_disp_fill(0, y - 2, list_w, row_h - 1, 0x2A69);
        }
        {
            /* Clip by whole UTF-8 characters, not bytes: cutting at a byte boundary split a Chinese glyph and the
             * panel showed a question mark mid-sentence. */
            char clipped[48];
            int n = 0;
            int chars = 0;
            const char *src = s_note_lines[i];
            while (*src && chars < 12) {
                unsigned char c = (unsigned char)*src;
                int len = 1;
                if ((c & 0xE0) == 0xC0) {
                    len = 2;
                } else if ((c & 0xF0) == 0xE0) {
                    len = 3;
                } else if ((c & 0xF8) == 0xF0) {
                    len = 4;
                }
                if (n + len >= (int)sizeof(clipped)) {
                    break;
                }
                for (int k = 0; k < len && *src; k++) {
                    clipped[n++] = *src++;
                }
                chars++;
            }
            clipped[n] = 0;
            tg_disp_text(4, y, clipped, sel ? 0xFFFF : 0xC618, -1, 1);
        }
    }
    char foot[48];
    snprintf(foot, sizeof(foot), "%d/%d 右滑返回", s_note_sel + 1, s_note_count);
    tg_disp_text(4, TG_DISP_H - 13, foot, 0x8C71, -1, 1);
    /* the icon column is drawn last so nothing can paint over it */
    {
        const int col_x = TG_DISP_W - 14;
        tg_disp_fill(col_x - 4, 0, 1, TG_DISP_H, 0x3186);
        draw_link_icons_at(col_x - 2);
        if (s_note_count > 0) {
            char idx[16];
            snprintf(idx, sizeof(idx), "%d", s_note_sel + 1);
            tg_disp_text(col_x - 3, TG_DISP_H - 14, idx, 0xFFFF, -1, 1);
        }
    }
}

static void draw_settings(void)
{
    draw_wallpaper();
    tg_disp_text(4, 2, "设置", 0xFFFF, -1, 1);

    if (s_set_sel >= SET_ITEMS) {
        s_set_sel = 0;
    }

    char line[40];
    /* Scrolling window: a fixed height list plus a scrollbar, instead of squeezing
     * every row into the visible area. */
    const int top = 12;
    const int row_h = 14;
    const int bottom = TG_DISP_H - 16;
    const int visible = (bottom - top) / row_h;
    int first = 0;
    if (SET_ITEMS > visible) {
        first = s_set_sel - visible + 1;
        const int max_first = SET_ITEMS - visible;
        if (first < 0) {
            first = 0;
        }
        if (first > max_first) {
            first = max_first;
        }
    }
    const int last = (first + visible < SET_ITEMS) ? first + visible : SET_ITEMS;

    for (int i = first; i < last; i++) {
        const int y = top + (i - first) * row_h;
        const bool sel = (i == s_set_sel);
        if (sel) {
            tg_disp_fill(0, y - 2, TG_DISP_W - 5, row_h - 2, 0x2A69);
            tri_right(2, y + 1, 0xFFFF);
        }
        switch (i) {
        case 0:
            snprintf(line, sizeof(line), "网络 %s", s_wifi ? "已连接" : "未连接");
            break;
        case 1:
            snprintf(line, sizeof(line), "操控 %s", tg_input_imu_mode() ? "头部" : "手势");
            break;
        case 2:
            snprintf(line, sizeof(line), "音量 %d%%", (int)s_volume);
            break;
        case 3:
            snprintf(line, sizeof(line), "手势教学");
            break;
        case 4: {
            extern bool tg_storage_no_card(void);
            extern bool tg_storage_mounted(void);
            snprintf(line, sizeof(line), "存储 %s",
                     tg_storage_mounted() ? "卡已挂载" : (tg_storage_no_card() ? "无卡" : "未挂载"));
            break;
        }
        case 5:
            snprintf(line, sizeof(line), "应用管理");
            break;
        case 6:
            snprintf(line, sizeof(line), "恢复出厂设置");
            break;
        default:
            /* Bluetooth is a system service, not an application, so this row is where the wearer decides whether the
             * glasses are discoverable at all. */
            snprintf(line, sizeof(line), "蓝牙广播 %s", tg_shell_ble_adv_want() ? "开" : "关");
            break;
        }
        tg_disp_text(14, y, line, sel ? 0xFFFF : 0x9CF3, -1, 1);
    }

    if (SET_ITEMS > visible) {
        const int track_x = TG_DISP_W - 3;
        const int track_y = top;
        const int track_h = bottom - top;
        int thumb_h = track_h * visible / SET_ITEMS;
        if (thumb_h < 9) {
            thumb_h = 9;
        }
        const int span = SET_ITEMS - visible;
        const int thumb_y = track_y + (track_h - thumb_h) * first / (span > 0 ? span : 1);
        tg_disp_fill(track_x, track_y, 2, track_h, 0x4208);
        tg_disp_fill(track_x, thumb_y, 2, thumb_h, 0xFFFF);
    }

    /* controls at the bottom, so the wearer always knows how to move and leave */
    tg_disp_text(4, TG_DISP_H - 12, "上下 选择", 0xDEDB, -1, 1);
    const char *quit = "右滑 返回";
    tg_disp_text(TG_DISP_W - tg_disp_text_width(quit, 1) - 4, TG_DISP_H - 12,
                 quit, 0xDEDB, -1, 1);
}

static void time_cache_load(void)
{
    if (!shell_nvs_ready()) {
        return;
    }

    nvs_handle_t h;
    if (nvs_open(TIME_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int64_t epoch = 0;
    if (nvs_get_i64(h, "epoch", &epoch) == ESP_OK && epoch > 1600000000) {
        s_cached_epoch = epoch;
        s_cached_uptime_s = esp_timer_get_time() / 1000000;
        s_cached_valid = true;
    }
    nvs_close(h);
}

static void time_cache_save(int64_t epoch)
{
    if (!shell_nvs_ready()) {
        return;
    }

    nvs_handle_t h;
    if (nvs_open(TIME_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i64(h, "epoch", epoch);
    nvs_commit(h);
    nvs_close(h);
    s_cached_epoch = epoch;
    s_cached_uptime_s = esp_timer_get_time() / 1000000;
    s_cached_valid = true;
}

/* tg_net provides the real state from its wifi events. Calling
 * esp_wifi_sta_get_ap_info here blocked the shell task inside the coprocessor RPC
 * and the UI stopped dead on the splash (41 frames, then silence). */
int tg_net_status(void) __attribute__((weak));

static bool wifi_sta_up(void)
{
    if (tg_net_status == NULL) {
        return s_status_wifi != 0;
    }
    return tg_net_status() >= 2;
}

/* Wall clock: SNTP when online, otherwise continue from the cached time. */
static void clock_update(void)
{
    /* The station can come up long after boot, so sample it before deciding to sync. */
    if (wifi_sta_up()) {
        s_wifi = 1;
    }

    if (s_wifi && !s_sntp_started) {
        setenv("TZ", "CST-8", 1);
        tzset();
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        /* A domestic server first: pool.ntp.org often cannot be reached through a phone or PC hotspot. */
        esp_sntp_setservername(0, "ntp.aliyun.com");
        esp_sntp_setservername(1, "cn.pool.ntp.org");
        esp_sntp_setservername(2, "pool.ntp.org");
        esp_sntp_init();
        s_sntp_started = true;
        ESP_LOGI(TAG, "SNTP started (waiting for the first answer)");
    }

    if (s_sntp_started && !s_time_valid && time(NULL) > 1600000000) {
        ESP_LOGI(TAG, "SNTP synced, wall clock is now usable");
    }

    /* keep trying until NVS answers: at boot the portal may not have
     * initialised it yet */
    if (!s_cached_valid && s_cache_load_tries < 10) {
        s_cache_load_tries++;
        time_cache_load();
    }

    const int64_t up_s = esp_timer_get_time() / 1000000;
    const time_t now = time(NULL);

    if (now > 1600000000) {
        s_time_valid = true;
        if (up_s - s_last_save_s > 60) {     /* refresh the cache, not the flash */
            s_last_save_s = up_s;
            time_cache_save((int64_t)now);
        }
        struct tm tm_local;
        localtime_r(&now, &tm_local);
        s_clock_h = tm_local.tm_hour;
        s_clock_m = tm_local.tm_min;
    } else if (s_cached_valid) {
        const time_t resumed = (time_t)(s_cached_epoch + (up_s - s_cached_uptime_s));
        struct tm tm_local;
        localtime_r(&resumed, &tm_local);
        s_clock_h = tm_local.tm_hour;
        s_clock_m = tm_local.tm_min;
    }
}

/* Compose: the destination screen slides in while the snapshot slides out.
 * Per row memcpy keeps this cheap enough for a full screen animation. */
/* horizontal slide, dir > 0: content moves right, so the old page leaves to the
 * right and the new one arrives from the left */
static void page_anim_compose_h(int o, int dir)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }
    if (o > TG_DISP_W) {
        o = TG_DISP_W;
    }
    for (int y = 0; y < TG_DISP_H; y++) {
        const int row = y * TG_DISP_W;
        for (int x = 0; x < TG_DISP_W; x++) {
            const uint16_t *src;
            int sx;
            if (dir >= 0) {
                if (x >= o) {
                    src = s_snap;
                    sx = x - o;
                } else {
                    src = s_target;
                    sx = x + (TG_DISP_W - o);
                }
            } else {
                if (x < TG_DISP_W - o) {
                    src = s_snap;
                    sx = x + o;
                } else {
                    src = s_target;
                    sx = x - (TG_DISP_W - o);
                }
            }
            if (sx < 0) {
                sx = 0;
            }
            if (sx >= TG_DISP_W) {
                sx = TG_DISP_W - 1;
            }
            fb[row + x] = src[row + sx];
        }
    }
    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
}

/* scale the snapshot by f/1000 around the centre, destination showing outside */
static void page_anim_compose_zoom(int f)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }
    if (f < 1) {
        f = 1;
    }
    const int cx = TG_DISP_W / 2;
    const int cy = TG_DISP_H / 2;
    const int hw = (TG_DISP_W * f) / 2000;
    const int hh = (TG_DISP_H * f) / 2000;
    for (int y = 0; y < TG_DISP_H; y++) {
        const int dy = y - cy;
        const int row = y * TG_DISP_W;
        for (int x = 0; x < TG_DISP_W; x++) {
            const int dx = x - cx;
            if (hw > 0 && hh > 0 && dx >= -hw && dx <= hw && dy >= -hh && dy <= hh) {
                int sx = cx + (dx * 1000) / f;
                int sy = cy + (dy * 1000) / f;
                if (sx < 0) {
                    sx = 0;
                }
                if (sx >= TG_DISP_W) {
                    sx = TG_DISP_W - 1;
                }
                if (sy < 0) {
                    sy = 0;
                }
                if (sy >= TG_DISP_H) {
                    sy = TG_DISP_H - 1;
                }
                fb[row + x] = s_snap[sy * TG_DISP_W + sx];
            } else {
                fb[row + x] = s_target[row + x];
            }
        }
    }
    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
}



static void page_anim_compose(int o, int prev_o)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }
    if (o > TG_DISP_H) {
        o = TG_DISP_H;
    }
    const int shift = TG_DISP_H - o;
    for (int y = 0; y < TG_DISP_H; y++) {
        const uint16_t *src;
        int sy;
        if (s_page_anim_dir > 0) {
            /* content moves up: old rows leave at the top, new ones enter below */
            if (y < shift) {
                src = s_snap;
                sy = y + o;
            } else {
                src = s_target;
                sy = y - shift;
            }
        } else {
            /* content moves down */
            if (y >= o) {
                src = s_snap;
                sy = y - o;
            } else {
                src = s_target;
                sy = y + shift;
            }
        }
        if (sy < 0) {
            sy = 0;
        }
        if (sy >= TG_DISP_H) {
            sy = TG_DISP_H - 1;
        }
        memcpy(&fb[y * TG_DISP_W], &src[sy * TG_DISP_W], TG_DISP_W * sizeof(uint16_t));
    }
    /* Both halves scroll every frame, so the whole panel really does change.
     * Marking only the split band left stale pixels above it, which showed up as
     * ghosting and black blocks. At 40 MHz SPI a full frame still fits the
     * budget. */
    (void)prev_o;
    tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
}

static void render(void)
{

    /* 统计：这一帧画了；dirty 全屏说明整块都要推。 */
    s_frames_drawn++;
    {
        const int64_t now_us = esp_timer_get_time();
        if (s_fps_win_us == 0) {
            s_fps_win_us = now_us;
        }
        s_fps_win_frames++;
        if (now_us - s_fps_win_us >= 1000000) {
            s_fps10 = (int)((int64_t)s_fps_win_frames * 10000000 / (now_us - s_fps_win_us));
            s_fps_win_us = now_us;
            s_fps_win_frames = 0;
        }
    }
    /* The app drives the panel itself; if the shell also flushed, both sides
     * would write the same dirty region and the picture would flicker. */
    if (s_page == PAGE_APP && !s_page_anim_on) {
        return;
    }
    if (s_page_anim_on) {
        const tg_page_t target = s_page_anim_to;
        int64_t p = (esp_timer_get_time() - s_page_anim_us) / 1000 * 1000 / PAGE_ANIM_MS;
        if (p > 1000) {
            p = 1000;
        }
        const int rem = 1000 - p;
        const int eased = 1000 - (rem * rem) / 1000;

        if (p >= 1000) {
            s_page_anim_on = false;
            s_page = target;
            memcpy((uint16_t *)tg_disp_fb(), s_target, TG_DISP_W * TG_DISP_H * sizeof(uint16_t));
            tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
        } else if (s_page_anim_axis == 2) {
            /* entering: grow from 1.0 to 1.9; leaving: shrink from 1.0 to 0.05 */
            int f = s_zoom_outward ? (1000 + (900 * eased) / 1000)
                                   : (1000 - (950 * eased) / 1000);
            if (f < 20) {
                f = 20;
            }
            page_anim_compose_zoom(f);
        } else if (s_page_anim_axis == 1) {
            page_anim_compose_h((TG_DISP_W * eased) / 1000, s_page_anim_dir);
        } else {
            const int offset = (TG_DISP_H * eased) / 1000;
            page_anim_compose(offset, s_page_anim_prev_off);
            s_page_anim_prev_off = offset;
        }
    if (s_modal_live) { draw_modal(); }   /* last layer: nothing may draw over a question */
        tg_disp_flush();
        s_frames++;
        return;
    }

    /* Entering TG HELPER starts the wake animation, whichever way the wearer arrived - the menu, a voice
     * wake, or the phone. Hooking it here rather than on one navigation path is what makes the second and
     * third visit put the orb back in the middle of the panel. */
    {
        static tg_page_t draw_prev = PAGE_SPLASH;
        if (s_page == PAGE_ASSISTANT && draw_prev != PAGE_ASSISTANT) {
            ai_wake_begin();
        }
        if (s_page == PAGE_MENU && draw_prev != PAGE_MENU) {
            /* Arriving on the menu FROM AN APPLICATION: ask for one wake-engine rebuild.
             *
             * Only from an application. The point is the "wake word stops answering after a few trips
             * through the applications" case, where the engine was paused while an app owned the screen.
             * Coming back from the assistant must NOT trigger it: the rebuild tears down and recreates the
             * audio path (~2 s), and a wearer who leaves the assistant and comes straight back started ASR
             * on a device that was still being rebuilt - "ASR 严重超时" on the second visit.
             */
            const bool from_app = (draw_prev == PAGE_APP || draw_prev == PAGE_CAMERA ||
                                   draw_prev == PAGE_GALLERY || draw_prev == PAGE_RECORDER);
            if (from_app) {
                s_sr_reset_pending = true;
            }
        }
        draw_prev = s_page;
    }
    render_page();
    if (s_modal_live) { draw_modal(); }   /* last layer: nothing may draw over a question */
    tg_disp_flush();
    s_frames++;
}

static void render_page(void)
{
    if (s_splash_out) {
        splash_out_draw();
        return;
    }
    if (s_page == PAGE_SPLASH) {
        draw_splash();
        return;
    }
    if (s_page == PAGE_APP) {
        /* the app draws itself; nothing to do here */
        return;
    }
    /* a new page reveals the wallpaper from its own direction */
    if ((int)s_page != s_wall_last_page) {
        s_wall_last_page = (int)s_page;
        wall_begin(s_page == PAGE_HOME ? -1 : 1);
    }
    switch (s_page) {
        case PAGE_HOME: draw_home(); break;
        case PAGE_MENU: draw_menu(); break;
        case PAGE_SETTINGS: draw_settings(); break;
        case PAGE_NOTIFY: draw_notify(); break;
        case PAGE_APPS: draw_apps(); break;
        case PAGE_ASSISTANT: draw_assistant(); break;
        case PAGE_GUIDE: draw_guide(); break;
        case PAGE_CAMERA:
        case PAGE_GALLERY:
        case PAGE_RECORDER:
            tg_app_draw();
            break;
        default: break;
    }
    /* the guide draws its own volume feedback; the overlay would cover
     * the hint line there */
    if (s_page != PAGE_GUIDE && s_page != PAGE_SETTINGS) {
        draw_volume_overlay();
    }
    if (s_page != PAGE_APP) {
        draw_toast();
    }
    /* A recording that outlived the recorder page says so, in the corner, on every page. */
    if (s_page != PAGE_RECORDER) {
        extern int tg_rec_badge(char *buf, int cap);
        char rec[24];
        if (tg_rec_badge(rec, sizeof(rec))) {
            const int w = tg_disp_text_width(rec, 1);
            tg_disp_fill(2, 1, w + 6, 11, 0x8000);
            tg_disp_fill(4, 4, 5, 5, 0xF800);
            tg_disp_text(11, 2, rec, 0xFFFF, -1, 1);
        }
    }
}

/* ---------------------------------------------------------------- input */

static void set_gesture(const char *g)
{
    strncpy((char *)s_last_gesture, g, sizeof(s_last_gesture) - 1);
    s_last_gesture[sizeof(s_last_gesture) - 1] = 0;
    s_gesture_count++;
}

/* Does this screen need the right swipe for its own navigation? Back then falls
 * back to the "away" gesture. */
static bool right_swipe_consumed(void)
{
    switch (s_page) {
    case PAGE_HOME:
        return true;                       /* grid navigation */
    case PAGE_MENU:
        return true;                       /* previous entry */
    case PAGE_SETTINGS:
        /* only the volume row needs left/right; everywhere else a right swipe
         * is free to mean "back" */
        return (s_set_sel == 2);
    default:
        return false;
    }
}

/* Jump to the app menu from anywhere; this is the escape hatch, so it must not
 * depend on the current page being healthy (a hung app included). */
static void go_to_menu(void)
{
    s_app_head = s_app_tail = 0;          /* drop anything the app queued */
    s_back_armed_us = 0;
    s_toast_until_us = 0;
    /* come back to the entry the app was opened from, not to the first one */
    s_sel = (s_app_slot >= 0 && s_app_slot < menu_total()) ? s_app_slot : 0;
    s_app_slot = -1;
    if (s_page == PAGE_APP) {
        s_app_revoked = true;                 /* tell the host to stop drawing */
        s_menu_bg_ok = false;              /* the cache may hold app pixels */
        page_anim_begin_zoom(PAGE_MENU, 0);   /* shrink towards the centre */
        s_redraw = true;
    } else if (s_page != PAGE_MENU) {
        page_anim_begin(PAGE_MENU, -1);
    }
}

/* Leave the current page one level. */
static void go_back(void)
{
    s_native_armed = false;
    /* The three native applications live on their own pages, and this function used to have no case
     * for them: the exit gesture closed the application and then asked to go back, nothing moved, and
     * the wearer was left on a page that no longer drew anything - "right swipe does not leave the
     * gallery", and the frozen frame looked like a hang. */
    if (s_page == PAGE_CAMERA || s_page == PAGE_GALLERY || s_page == PAGE_RECORDER) {
        s_sel = (s_app_slot >= 0 && s_app_slot < menu_total()) ? s_app_slot : 0;
        s_app_slot = -1;
        page_anim_begin_zoom(PAGE_MENU, 0);     /* shrink back to the menu */
        return;
    }
    if (s_page == PAGE_APP) {
        go_to_menu();                 /* leave the app, one level up */
        return;
    }
    if (s_page == PAGE_APPS) {
        page_anim_begin_zoom(PAGE_SETTINGS, 0);  /* one level up: settings */
        return;
    }
    if (s_page == PAGE_SETTINGS) {
        s_sel = 0;
        page_anim_begin_zoom(PAGE_MENU, 0);      /* shrink back to the menu */
    } else if (s_page == PAGE_MENU) {
        s_sel = 0;
        page_anim_begin_axis(PAGE_HOME, 1, 1);
    }
}

/* Leave the assistant from any state: stop the task (which releases the codec and the
 * network), clear the panel and animate back to where the wearer came from. Every exit
 * path goes through here so the animation and the cancel can never disagree. */
static void assistant_leave(void)
{
    tg_ai_cancel();
    tg_ai_forget();
    /* No tg_sr_restart() here. The restart tears down the I2S channels and the model, and the
     * assistant task is usually still inside its recording call at this moment - doing it here
     * pulled the audio path out from under that task and reset the board (right swipe while
     * listening). The turn's own end already restarts the engine, after the task is done. */
    /* The tail of the spoken answer is still in the air; without restarting the cooldown
     * here the microphone hears it and wakes the assistant again straight away. */
    s_wake_last_us = esp_timer_get_time();
    s_ai_abort = true;
    s_ai_active = false;
    s_ai_state = 0;
    s_ai_text[0][0] = 0;
    s_ai_lines = 0;
    s_ai_scroll_y = 0;
    const tg_page_t to = s_ai_return_valid ? (tg_page_t)s_ai_return_page : PAGE_MENU;
    ESP_LOGI(TAG, "assistant left by gesture -> page %d", (int)to);
    if (!s_page_anim_on && to != PAGE_ASSISTANT) {
        page_anim_begin(to, 1);
    } else {
        s_page = to;
        s_redraw = true;
    }
}

static void handle_gesture(const char *g)
{
    /* A question owns the screen while it is up: right confirms, left refuses, everything else is swallowed so a
     * stray swipe cannot start an application underneath the dialog. */
    if (s_modal_live) {
        if (strcmp(g, "right") == 0) {
            s_modal_answer = 1;
            s_modal_flash_side = 1;
            s_modal_flash_us = esp_timer_get_time();
            s_redraw = true;
        } else if (strcmp(g, "left") == 0) {
            s_modal_answer = 2;
            s_modal_flash_side = 2;
            s_modal_flash_us = esp_timer_get_time();
            s_redraw = true;
        }
        return;
    }

    /* A stuck application cannot service gestures, so the shell honours the way out itself. */
    if (s_py_hang && g != NULL && strcmp(g, "right") == 0) {
        ESP_LOGW(TAG, "right swipe while the application is unresponsive: returning");
        tg_shell_py_hang(false);
        s_app_revoked = true;
        s_redraw = true;
        return;
    }
    tg_shell_touch_activity();
    /* Global escape while the assistant owns the screen, in every state: two "away"
     * gestures within 2.5 s, or one right swipe, leaves it at once and plays the page
     * animation. This used to be a single gesture handled inside the page branch, so a
     * turn that was thinking or speaking could hold the wearer hostage. */
    if (s_page == PAGE_ASSISTANT || s_ai_active) {
        const bool on_page = (s_page == PAGE_ASSISTANT);
        const bool wants_exit = (strcmp(g, "away") == 0 || strcmp(g, "back") == 0 ||
                                 strcmp(g, "left") == 0 || strcmp(g, "right") == 0);
        if (wants_exit) {
            /* Armed, not timed: the first gesture after entering may never be an exit. The gesture that
             * opens the page - and the hand withdrawing straight after it - used to close it again at
             * once, which is the "误退出" the wearer kept hitting. */
            /* Disarmed only for the first moment after the page appears: that guard exists so the gesture that
             * opens the page cannot close it again. It used to stay disarmed until some other gesture arrived,
             * which left the wearer unable to leave while a turn was listening or thinking. */
            const bool still_disarming =
                (esp_timer_get_time() - s_ai_open_us) < 1200 * 1000;
            if (on_page && !s_ai_armed && still_disarming) {
                ESP_LOGI(TAG, "assistant: %s ignored, the page just appeared", g);
                return;
            }
            assistant_leave();
            return;
        }
        if (on_page) {
            s_ai_armed = true;           /* any other gesture arms leaving */
        }
    }
    if (s_ai_active && s_page != PAGE_ASSISTANT) {
        /* the answer is playing in the background: any gesture stops it, because there
         * is no assistant page on screen to aim at */
        s_ai_abort = true;
        s_ai_active = false;
        ESP_LOGI(TAG, "background playback stopped by %s", g);
        return;
    }
    /* The assistant has no navigation of its own: any back-like gesture leaves it and
     * cancels whatever it was doing. Without this the wearer was trapped on the page. */
    if (s_page == PAGE_ASSISTANT) {
        if (strcmp(g, "forward") == 0) {
            /* Hand towards the sensor = start talking, the same entry point the wake word
             * uses, so the wearer does not have to say TGAI when the page is already open. */
            if (!tg_ai_running()) {
                assistant_open();
                toast_show("聆听中", 1200);
            }
            return;
        }
        if (strcmp(g, "up") == 0 || strcmp(g, "down") == 0) {
            /* manual scroll: one line per gesture, and the drift pauses so the reader is
             * not fighting the automatic movement */
            const float max_scroll = (float)(s_ai_lines * AI_LINE_H - AI_VISIBLE_H);
            if (strcmp(g, "up") == 0) {
                s_ai_scroll_y -= AI_LINE_H;
            } else {
                s_ai_scroll_y += AI_LINE_H;
            }
            if (s_ai_scroll_y < 0) {
                s_ai_scroll_y = 0;
            }
            if (max_scroll > 0 && s_ai_scroll_y > max_scroll) {
                s_ai_scroll_y = max_scroll;
            }
            if (max_scroll <= 0) {
                s_ai_scroll_y = 0;
            }
            s_ai_auto_scroll = false;
            s_ai_scroll_target = -1;
            s_ai_scroll_hold_us = esp_timer_get_time() + 4 * 1000 * 1000;
            s_redraw = true;
            return;
        }
        if (strcmp(g, "anticlockwise") == 0) {
            /* Rotating the hand towards the sensor used to arm a photo; the near gesture now
             * starts the conversation, so aiming a question moved here. */
            tg_ai_attach_photo();
            toast_show("已准备拍照，请提问", 1600);        }
        if (strcmp(g, "left") == 0 || strcmp(g, "back") == 0 || strcmp(g, "away") == 0) {
            ESP_LOGI(TAG, "assistant cancelled by gesture %s", g);
            s_ai_abort = true;
            s_ai_state = 0;
            s_ai_text[0][0] = 0;
            s_ai_lines = 0;
            s_page = s_ai_return_page;
            s_sel = 0;
            s_redraw = true;
            return;
        }
    }
    /* The native applications get first refusal: they use forward/left/right for their own controls and
     * leave everything else to the shell as navigation.
     *
     * Whether a gesture may leave is decided by sequence, not by time:
     *
     *   - a page starts disarmed, so the first gesture - the one that opened it, or the hand withdrawing
     *     straight after - cannot close it even if the sensor reports it as "away";
     *   - any gesture that is not an exit arms the page, whether the application consumes it or not;
     *   - once armed, one exit gesture leaves.
     *
     * That replaces a two second grace window and a "twice within 1.5 s" rule. Both were clocks, and a
     * clock decides the wrong thing whenever the wearer moves at a different speed than the code expects.
     */
    if (s_page == PAGE_CAMERA || s_page == PAGE_GALLERY || s_page == PAGE_RECORDER) {
        /* A shot owns the page: while the application is busy nothing may leave it. */
        extern bool tg_app_busy(void);
        if (tg_app_busy()) {
            return;
        }
        /* The application may claim a gesture the shell would otherwise read as "leave": the recorder
         * needs right = cancel inside a recording's detail view. Ask before deciding. */
        extern bool tg_app_claim_gesture(const char *g);
        if (tg_app_claim_gesture(g)) {
            tg_app_gesture(g);
            return;
        }
        const bool wants_exit = (strcmp(g, "back") == 0 || strcmp(g, "away") == 0 ||
                                 strcmp(g, "down") == 0 || strcmp(g, "right") == 0);
        if (wants_exit) {
            if (!s_native_armed) {
                ESP_LOGI(TAG, "native page: %s ignored, the page is not armed yet", g);
                return;
            }
            tg_app_close();
            go_back();
            return;
        }
        s_native_armed = true;              /* any other gesture arms the page */
        if (tg_app_gesture(g)) {
            return;
        }
    }
    set_gesture(g);

    /* A page transition owns the screen. Remember the latest gesture instead of
     * throwing it away: the wearer keeps swiping while the animation plays. */
    if (s_page_anim_on) {
        snprintf(s_pending_g, sizeof(s_pending_g), "%s", g);
        s_pending_valid = true;
        return;
    }

    /* Ignore repeats: the same gesture inside DEBOUNCE_MS is the sensor
     * re-reporting one wave, and acting on it would step the menu twice. */
    const int64_t now_us = esp_timer_get_time();
    if (strcmp(g, s_last_debounce) == 0 && (now_us - s_last_debounce_us) < 100 * 1000) {
        return;
    }
    snprintf(s_last_debounce, sizeof(s_last_debounce), "%s", g);
    s_last_debounce_us = now_us;


    /* In app mode gestures belong to the app, except the escape: the wearer must
     * always be able to get out of an app that stopped responding. */
    if (s_page == PAGE_APP) {
        /* The hand withdraws right after the confirm tap and that reads as BACK.
         * Nothing may leave an app during the first two seconds. */
        if (esp_timer_get_time() - s_app_enter_us < 2000 * 1000) {
            return;
        }
        if (strcmp(g, "back") == 0) {
            /* Two presses: one to ask, one to confirm. An app can wedge itself and
             * the away gesture has to stay safe to use for that case. */
            const int64_t now = esp_timer_get_time();
            if (s_back_armed_us != 0 && (now - s_back_armed_us) < 2500000) {
                s_back_armed_us = 0;
                go_to_menu();
            } else {
                s_back_armed_us = now;
                toast_show("再远离一次 退出", 2000);
                s_redraw = true;
            }
            return;
        }
        if (strcmp(g, "right") == 0) {
            s_back_armed_us = 0;
            go_to_menu();
            return;
        }
        const int next = (s_app_head + 1) % APP_Q;
        if (next != s_app_tail) {
            snprintf(s_app_q[s_app_head], sizeof(s_app_q[0]), "%s", g);
            s_app_head = next;
        }
        return;
    }

    /* Volume is global: clockwise = louder, counter-clockwise = quieter. */
    if (strcmp(g, "clockwise") == 0 || strcmp(g, "counterclockwise") == 0) {
        tg_shell_set_volume(s_volume + ((strcmp(g, "clockwise") == 0) ? 5 : -5));
        /* On the guide page this gesture may also be the challenge itself, so it is not
         * swallowed there. */
        if (s_page != PAGE_GUIDE) {
            return;
        }
    }

    if (s_page == PAGE_GUIDE) {
        const guide_req_t req = k_guide[s_guide_step].req;
        bool ok = false;
        switch (req) {
        case REQ_HORIZ:
            ok = (strcmp(g, "left") == 0) || (strcmp(g, "right") == 0);
            break;
        case REQ_VERT:
            ok = (strcmp(g, "up") == 0) || (strcmp(g, "down") == 0);
            break;
        case REQ_CW:
            ok = (strcmp(g, "clockwise") == 0);
            break;
        case REQ_FWD:
        default:
            ok = (strcmp(g, "forward") == 0);
            break;
        }

        s_guide_fb = ok ? 1 : 2;
        s_guide_fb_us = esp_timer_get_time();
        if (ok) {
            if (s_guide_step >= GUIDE_STEPS - 1) {
                tg_shell_mark_guide_done();
                guide_step_put(0);
                if (s_guide_from_settings) {
                    s_guide_from_settings = false;
                    s_page = PAGE_SETTINGS;
                    s_set_sel = 3;
                } else {
                    s_page = PAGE_HOME;   /* first boot walkthrough finished */
                    s_sel = 0;
                }
                s_guide_step = 0;
            } else {
                s_guide_step++;
                guide_step_put(s_guide_step);
            }
        }
        s_redraw = true;
        return;
    }

    if (s_page == PAGE_HOME && strcmp(g, "up") == 0) {
        /* swipe up on the main screen opens the app menu */
        s_sel = 0;
        page_anim_begin(PAGE_MENU, 1);
        return;
    }

    if (s_page == PAGE_MENU && strcmp(g, "down") == 0) {
        page_anim_begin(PAGE_HOME, -1);
        return;
    }

    if (strcmp(g, "back") == 0) {
        const int64_t now_b = esp_timer_get_time();
        /* A swipe is often followed by the sensor reporting BACK as the hand
         * leaves the field; treat that as part of the same movement. */
        if ((now_b - s_last_dir_us) < 600 * 1000) {
            return;
        }
        /* Guard the confirm: after a forward the hand has to withdraw, and that
         * withdrawal is reported as BACK. Ignore it long enough that a slow hand
         * cannot cancel what was just confirmed. */
        if ((now_b - s_last_forward_us) < FORWARD_BACK_GUARD_MS * 1000) {
            return;
        }
        /* the entrance animation is still playing: a BACK here is the hand
         * withdrawing, not a request to leave what we just opened */
        if (s_page_anim_on && s_page_anim_to == PAGE_APP) {
            return;
        }
        if (s_page == PAGE_HOME) {
            return;
        }
        /* Second away inside the window: head for the desktop, from wherever
         * we are - this is also the rescue when an app stopped drawing. */
        if (now_b < s_back_armed_us) {
            /* second away: go to the app menu from anywhere - the rescue route */
            s_back_armed_us = 0;
            s_toast_until_us = 0;
            s_app_head = s_app_tail = 0;
            s_sel = 0;
            if (s_page == PAGE_APP) {
                s_app_revoked = true;
                s_menu_bg_ok = false;
                s_page = PAGE_MENU;          /* instant: the app may be stuck */
                s_redraw = true;
            } else if (s_page == PAGE_MENU) {
                go_back();                   /* menu -> home */
            } else {
                go_to_menu();                /* settings/guide -> menu */
            }
            return;
        }

        /* First press only asks. Navigating here was the bug: the toast appeared
         * and the page had already changed. */
        s_back_armed_us = now_b + 2500000;
        toast_show("再远离一次 返回", 2000);
        s_redraw = true;
        return;
    }

    if (strcmp(g, "forward") == 0) {
        s_last_forward_us = esp_timer_get_time();
        if (s_page == PAGE_SETTINGS) {
            /* confirm on the mode row flips hand gestures <-> head movement */
            if (s_set_sel == 1) {
                tg_input_set_mode(!tg_input_imu_mode());
                s_redraw = true;
            } else if (s_set_sel == 5) {
                s_apps_sel = 0;
                page_anim_begin(PAGE_APPS, 1);
            } else if (s_set_sel == 3) {
                /* the walkthrough lives here now, not on the home screen */
                s_guide_step = 0;
                s_guide_fb = 0;
                s_guide_from_settings = true;
                page_anim_begin(PAGE_GUIDE, 1);
            } else if (s_set_sel == 7) {
                const bool on = !tg_shell_ble_adv_want();
                tg_shell_ble_adv_set(on);
                toast_show(on ? "蓝牙广播 开" : "蓝牙广播 关", 1500);
            } else if (s_set_sel == 6) {
                /* Destructive: the first press only asks. */
                extern void tg_factory_reset(void);
                static int64_t s_fac_armed_us;
                const int64_t now_f = esp_timer_get_time();
                if (s_fac_armed_us == 0 || (now_f - s_fac_armed_us) > 8000000) {
                    s_fac_armed_us = now_f;
                    toast_show("再按一次 恢复出厂", 2500);
                } else {
                    toast_show("正在恢复出厂…", 3000);
    if (s_modal_live) { draw_modal(); }   /* last layer: nothing may draw over a question */
                    tg_disp_flush();
                    tg_factory_reset();
                }
            }
            s_redraw = true;
        } else if (s_page == PAGE_MENU) {
            /* Only open a settled screen.
             *
             * While a swipe is animating, the page indicator already shows the new index while the labels are still
             * sliding, so a press at that instant can open the entry the wearer is not looking at - reported as
             * "I wanted the bad apple and it opened breathing". Waiting for the slide to finish costs at most
             * MENU_ANIM_MS and makes the press mean exactly what the panel shows. */
            const int total_m = menu_total();
            const int64_t progress_m = (esp_timer_get_time() - s_menu_anim_us) / 1000 * 1000 / MENU_ANIM_MS;
            const bool sliding_m = (progress_m < 1000) && (s_menu_prev >= 0) &&
                                   (s_menu_prev < total_m) && (s_menu_prev != s_sel);
            if (sliding_m) {
                ESP_LOGW(TAG, "press ignored: menu still sliding (%d%%, sel=%d prev=%d)",
                         (int)(progress_m / 10), (int)s_sel, (int)s_menu_prev);
                s_redraw = true;
                return;
            }
            app_open(s_sel);
        } else if (s_page == PAGE_HOME) {
            if (s_sel == 1) {
                s_set_sel = 0;
                s_page = PAGE_SETTINGS;
                s_redraw = true;
            } else {
                s_sel = 0;
                page_anim_begin(PAGE_MENU, 1);
            }
        }
        return;
    }

    if (strcmp(g, "left") == 0 || strcmp(g, "right") == 0) {
        /* left swipe moves forward (index +1), right goes back */
        const int d = (strcmp(g, "left") == 0) ? 1 : -1;
        /* The notification centre owns the right swipe: there it means "back to the clock", and the
         * "hand leaving the sensor" guard below would otherwise swallow it because a left swipe just
         * happened. Handled before that guard on purpose - the two meanings cannot collide here. */
        if (s_page == PAGE_NOTIFY && d < 0) {
            page_anim_begin(PAGE_HOME, -1);
            return;
        }
        /* after a confirm, ignore a right swipe for the same window: it is the
         * hand leaving the sensor, not a deliberate "back" */
        if (d < 0 && (esp_timer_get_time() - s_last_forward_us) < FORWARD_BACK_GUARD_MS * 1000) {
            return;
        }
        s_last_dir_us = esp_timer_get_time();

        /* Prefer the right swipe for "back"; pages that need it for their own
         * navigation keep it and the away gesture stays the fallback. */
        if (d < 0 && !right_swipe_consumed() && s_page != PAGE_HOME) {
            go_back();
            return;
        }
        if (s_page == PAGE_SETTINGS) {
            /* left/right only means something on the volume row; on the other
             * rows the swipe has already been used as "back" above */
            if (s_set_sel == 2) {
                int v = (int)s_volume + (d > 0 ? 10 : -10);
                if (v < 0) {
                    v = 0;
                }
                if (v > 100) {
                    v = 100;
                }
                s_volume = (uint8_t)v;
            }
            s_redraw = true;
            return;
        }
        if (s_page == PAGE_NOTIFY) {
            if (strcmp(g, "right") == 0) {
                /* right always leaves the notification centre; positive sign moves it out to the right */
                page_anim_begin(PAGE_HOME, 1);
            } else if (strcmp(g, "left") == 0 && s_note_count > 0) {
                /* left throws the highlighted notification away, with a short slide before it goes */
                s_note_del_idx = s_note_sel;
                s_note_del_us = esp_timer_get_time();
                s_redraw = true;
            }
            return;
        }
        if (s_page == PAGE_HOME) {
            /* swiping left from the clock opens the notification centre */
            if (strcmp(g, "left") == 0) {
                s_note_sel = 0;
                /* negative sign: the page's left part is drawn at the right edge first, so it enters from the right */
                page_anim_begin(PAGE_NOTIFY, -1);
                return;
            }
            int col = s_sel % GRID_COLS + d;
            if (col >= 0 && col < GRID_COLS) {
                s_sel = s_sel / GRID_COLS * GRID_COLS + col;
                s_redraw = true;
            }
        } else if (s_page == PAGE_MENU) {
            const int total = menu_total();
            if (total > 0) {
                /* wrap around: the wearer should never hit a dead end */
                int v = (s_sel + d + total) % total;
                s_menu_prev = s_sel;
                s_menu_dir = -d;   /* content follows the hand, index goes the other way */
                s_sel = v;
                s_menu_anim_us = esp_timer_get_time();
                s_arrow_us = s_menu_anim_us;
                s_redraw = true;
            }
        } else {
            int v = s_sel + d;
            if (v >= 0 && v < GRID_COLS * GRID_ROWS) {
                s_sel = v;
                s_redraw = true;
            }
        }
        return;
    }

    if (strcmp(g, "up") == 0 || strcmp(g, "down") == 0) {
        const int d = (strcmp(g, "down") == 0) ? 1 : -1;
        s_last_dir_us = esp_timer_get_time();
        if (s_page == PAGE_SETTINGS) {
            /* up/down walks the cursor; the value is changed with left/right */
            s_set_sel = (s_set_sel + d + SET_ITEMS) % SET_ITEMS;
            s_redraw = true;
            return;
        }
        if (s_page == PAGE_APPS) {
            if (s_app_count > 0) {
                s_apps_sel = (s_apps_sel + d + s_app_count) % s_app_count;
                s_redraw = true;
            }
            return;
        }
        if (s_page == PAGE_NOTIFY) {
            if (s_note_count > 0) {
                s_note_sel = (s_note_sel + d + s_note_count) % s_note_count;
                s_redraw = true;
            }
            return;
        }
        if (s_page == PAGE_HOME) {
            int row = s_sel / GRID_COLS + d;
            if (row >= 0 && row < GRID_ROWS) {
                s_sel = row * GRID_COLS + s_sel % GRID_COLS;
                s_redraw = true;
            }
        } else {
            const int limit = (s_page == PAGE_MENU) ? menu_total() : GRID_COLS * GRID_ROWS;
            int v = s_sel + d;
            if (v >= 0 && v < limit) {
                s_sel = v;
                s_redraw = true;
            }
        }
        return;
    }
}

/* ----------------------------------------------------------------- task */


/* ------------------------------------------------------------- wake word */
/* Probes the microphone for "T-G-A-I" on its own low priority task. Two consecutive
 * hits above the threshold are needed, so a single noisy window cannot wake the
 * assistant. The shell only reads the flag, which keeps the UI responsive while the
 * probe records and scores. */
#define WAKE_THRESHOLD 0.75f
extern int tg_kws_probe(float *score, int *rms);
extern bool tg_kws_preinit(void);

static volatile bool s_wake_hit;
static volatile bool s_wake_open_ai;
static volatile bool s_wake_wait_menu;
static volatile bool s_wake_enabled = true;      /* off until asked: a self-triggering probe
                                           * opened the assistant in a loop */
static volatile float s_wake_last_score;
static volatile int s_wake_last_rms;
static TaskHandle_t s_wake_task;

static int s_wake_sr;          /* the vendor engine owns the wake word */

static void wake_task(void *arg)
{
    (void)arg;
    int streak = 0;
    int weak = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(120));   /* the probe itself now takes about a second */
        /* The assistant page is only skipped while the assistant is actually running:
         * sitting on it in standby must still answer the wake word, otherwise the page
         * becomes a dead end. */
        /* Probing continues while the assistant thinks or speaks, so saying the wake word
         * again interrupts it. Only the listening state is skipped: the microphone is
         * already recording then, and two readers on the codec do not coexist. */
        /* Probe while the assistant thinks, but not while it speaks: without echo
         * cancellation the microphone hears the answer, and an answer that says the
         * assistant's own name scored 1.00 and interrupted itself. Playback is stopped by
         * a gesture instead. */
        if (!s_wake_enabled || !s_running || s_ai_state == 1 || s_ai_state == 3) {
            streak = 0;
            weak = 0;
            continue;
        }
        /* never probe again right after a wake: the assistant's own audio would be
         * heard through the microphone and could trigger it again */
        if (s_wake_last_us != 0 &&
            (esp_timer_get_time() - s_wake_last_us) < 3 * 1000 * 1000) {   /* 8 s locked the wearer
"
                                                                            * out of repeating the wake;
"
                                                                            * the answer tail is gone
"
                                                                            * long before three */
            continue;
        }
        if (!s_wake_sr) {
            int sr_ready = 0, sr_hits = 0, sr_sc = 0, sr_ph = 0;
            tg_sr_status(&sr_ready, &sr_hits, &sr_sc, &sr_ph);
            if (sr_ready) {
                s_wake_sr = 1;          /* stop probing before the engine starts capturing */
                tg_sr_start_task();
                vTaskDelay(pdMS_TO_TICKS(700));
                ESP_LOGI(TAG, "wake word: esp-sr MultiNet (local model retired)");
                continue;
            }
        }
        if (s_wake_sr) {
            if (tg_sr_take_hit()) {
                int ready = 0, hits = 0, sc = 0, phr = 0;
                tg_sr_status(&ready, &hits, &sc, &phr);
                s_wake_hits++;
                s_wake_hit_score = sc;
                s_wake_hit_rms = 0;
                ESP_LOGI(TAG, "wake (esp-sr) prob %d, phrase %s", sc, tg_sr_phrase(phr));
                /* The engine must let go of the microphone before the assistant records or
                 * speaks: two readers on one I2S channel reboot the board, which is exactly
                 * what happened right after the first successful wake. */
                tg_sr_pause();
                vTaskDelay(pdMS_TO_TICKS(80));   /* let the reader leave i2s_channel_read */
                if (tg_ai_running()) {
                    tg_ai_barge_in();
                } else {
                    assistant_open();
                }
                s_wake_last_us = esp_timer_get_time();
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            if (!tg_ai_running() && tg_sr_paused()) {
                tg_sr_resume();
            }
            continue;
        }
        float score = 0;
        int rms = 0;
        s_wake_probes++;
        const int r = tg_kws_probe(&score, &rms);
        s_wake_last_score = score;
        s_wake_last_rms = rms;
        if (rms > 0 && rms < s_wake_floor_rms * 3 / 2) {
            s_wake_floor_rms = (s_wake_floor_rms * 7 + rms) / 8;
            if (s_wake_floor_rms < 100) {
                s_wake_floor_rms = 100;
            }
        }
        if (score >= 0.30f) {
            ESP_LOGI(TAG, "probe %.2f rms %d", score, rms);
        }
        if (r == 1) {
            /* Measured on this board with the current model: 74 recordings of the room
             * never exceeded 0.65, the wearer's voice reaches 0.79-0.99. So one very
             * confident window is enough, two medium ones also work, and three weak ones
             * do too - the phrase spans more than one window but the exact split depends
             * on when the wearer starts. */
            /* Two factors, because either one alone has failed in practice: ambient noise
             * can score high but arrives near the room floor, and a voice from across the
             * room can be loud but ambiguous. Accepted when the score is unambiguous at any
             * level above the probe gate, or when a merely good score arrives at speech
             * level (the microphone sits at the ear, so the wearer's own voice is far
             * above the floor), or when three good windows agree. */
            const int floor_now = tg_kws_floor();
            const int loud_rms = floor_now * 5 / 2 < 600 ? 600 : floor_now * 5 / 2;
            const bool loud = rms >= loud_rms;
            /* Evidence from this board: the room measures 130-430 rms and never scored
             * above 0.65 across 74 recordings, but one loud event (3024 rms!) reached 0.869
             * and a single window was enough to wake it while nobody spoke. So a single
             * window is never accepted below 0.95, and the phrase itself has to agree
             * across at least two windows - it is 1.5 s long and the window 2 s, so a
             * genuine wake always covers two of them. */
            if (score >= 0.95f && loud) {
                streak = 2;
            } else if (score >= 0.65f && loud) {
                streak++;
            } else {
                streak = 0;
            }
            weak = (score >= 0.55f && loud) ? weak + 1 : 0;
            if (streak >= 2 || weak >= 3) {
                streak = 0;
                weak = 0;
                s_wake_hit = true;
                s_wake_last_us = esp_timer_get_time();
                s_wake_hits++;
                s_wake_hit_score = (int)(score * 1000.0f);
                s_wake_hit_rms = rms;
                s_wake_floor_rms = floor_now;
                ESP_LOGI(TAG, "wake! %.2f rms %d floor %d", score, rms, floor_now);
            }
        } else {
            streak = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(60));
    }
}

/* Test hook: pretend the wake word was heard, without any audio or model involved.
 * Used to tell the wake path apart from the model path when isolating a crash. */
void tg_shell_fake_wake(void)
{
    s_wake_hit = true;
}

void tg_shell_wake_status(float *score, int *rms)
{
    *score = s_wake_last_score;
    *rms = s_wake_last_rms;
}

bool tg_shell_wake_on(void)
{
    return s_wake_enabled;
}

int tg_shell_wake_probes(void)
{
    return s_wake_probes;
}

void tg_shell_wake_hits(int *hits, int *score1000, int *rms, int *floor_rms)
{
    *hits = s_wake_hits;
    *score1000 = s_wake_hit_score;
    *rms = s_wake_hit_rms;
    *floor_rms = s_wake_floor_rms;
}

void tg_shell_wake_enable(bool on)
{
    s_wake_enabled = on;
    ESP_LOGI(TAG, "wake word %s", on ? "enabled" : "disabled");
}

static bool s_ai_inited;

static void assistant_ensure_init(void)
{
    if (!s_ai_inited) {
        s_ai_inited = true;
        tg_ai_init();
    }
}

static void wake_task_start(void)
{
    if (!s_wake_enabled) {
        ESP_LOGI(TAG, "wake word off (enable with /ctl?wake=1)");
        return;
    }
    if (s_wake_task != NULL) {
        return;
    }
    /* The vendor engine is the wake word when its model partition is present; the local
     * model stays as the fallback so a missing model cannot make the device deaf. */
    /* The vendor engine is the wake word now. The local model is only started if that engine
     * cannot come up, so the device is never deaf - and its probe task never competes for the
     * microphone while esp-sr is listening. */
    tg_sr_start();
    if (xTaskCreatePinnedToCore(wake_task, "tg_wake", 16384, NULL, 3, &s_wake_task, 1) != pdPASS) {
        ESP_LOGW(TAG, "wake task not created");
        return;
    }
    if (!tg_kws_preinit()) {
        ESP_LOGE(TAG, "wake word model not initialised");
        return;
    }
    ESP_LOGI(TAG, "wake word listening");
}

/* ---- Resident Bluetooth advertising -----------------------------------------
 *
 * The glasses must be discoverable without any application running: a phone that cannot find them is a product
 * defect, not a missing feature, and no third-party code should have to be launched for it. tg_ble_svc is frozen -
 * it ships inside the firmware, not on the card - and this task starts it as soon as the radio answers, retrying
 * until it does. The preference lives in NVS so the settings page can turn advertising off.
 */
#define TG_BLE_NVS_NS   "tgos"
#define TG_BLE_NVS_KEY  "ble_adv"

static bool s_ble_adv_want = true;      /* preference, loaded from NVS at start */
static bool s_ble_adv_up;               /* the service itself reported success */
static int64_t s_ble_adv_next_us;       /* earliest time for the next attempt */
static volatile bool s_ble_hw_ready;    /* the console reported the controller initialised and enabled */

bool tg_shell_ble_adv_want(void)
{
    return s_ble_adv_want;
}

bool tg_shell_ble_adv_up(void)
{
    return s_ble_adv_up;
}

void tg_shell_ble_hw_ready(void)
{
    /* The radio answers HCI only after esp_hosted_bt_controller_init/enable have both returned success, which the
     * console does about seven seconds after boot. Before that every attempt is a guaranteed timeout, and while an
     * application owns the screen the start hook is not even reached - so the request is latched here and the next
     * idle pass picks it up immediately. */
    if (!s_ble_hw_ready) {
        s_ble_hw_ready = true;
        s_ble_adv_next_us = 0;
        ESP_LOGI(TAG, "ble controller reported ready; advertising will start on the next idle pass");
    }
}

void tg_shell_ble_adv_set(bool on)
{
    /* Only the preference is changed here. Starting or stopping the service is interpreter work and belongs to the
     * shell task, which owns the interpreter; doing it on the caller's task (the HTTP server) would touch it from the
     * wrong thread. */
    s_ble_adv_want = on;
    if (on) {
        s_ble_adv_next_us = 0;
    }
    nvs_handle_t h;
    if (nvs_open(TG_BLE_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, TG_BLE_NVS_KEY, on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "ble advertising preference set to %s", on ? "on" : "off");
}

static void shell_task(void *arg)
{
    tg_disp_bind_owner();   /* this task owns the panel */
    /* Watched: a freeze here is what "the device hung" looks like, and in panic mode the board
     * reboots and names the task instead of sitting dead until the battery is pulled. */
    assistant_ensure_init();
    wake_task_start();
    (void)arg;

    /* Bring the gesture sensor up from the task, not from Python: the UI must
     * work even if nothing ever imported tg_input. */
    /* One attempt, not fifteen with a wait in between: the gesture task retries on its own, and
     * blocking the control task here meant the browser of buttons, the screen animation and every
     * gesture stayed dead for seconds after boot - on battery with a card in, much longer. */
    if (!tg_input_ready() && tg_input_open()) {
        ESP_LOGI(TAG, "input ready");
    }
    if (!tg_input_ready()) {
        ESP_LOGW(TAG, "gesture sensor unavailable, UI runs without input");
    }
    s_redraw = true;

    {
        nvs_handle_t h;
        uint8_t v = 1;
        if (nvs_open(TG_BLE_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, TG_BLE_NVS_KEY, &v) != ESP_OK) {
                v = 1;          /* nothing stored yet: advertise, that is the product behaviour */
            }
            nvs_close(h);
        }
        s_ble_adv_want = (v != 0);
        /* Do not ask for the radio in the first seconds.
         *
         * Measured at boot: bluetooth.BLE() raises OSError(116) at 5.6 s, and an attempt at 6.4 s "succeeds" while the
         * controller still answers HCI with a timeout (ogf=0x03 ocf=0x0003, BLE_HS_ETIMEOUT_HCI), so advertising is
         * accepted by the host stack and never transmitted. The hosted BT controller finishes coming up around 8.3 s;
         * waiting well past that means the first attempt is the one that works. */
        s_ble_adv_next_us = esp_timer_get_time() + 20000000;
        ESP_LOGI(TAG, "ble advertising preference from NVS: %s (first attempt in 20 s)", s_ble_adv_want ? "on" : "off");
    }

    int64_t last_clock = 0;
    int64_t hang_since_us = 0;
    while (s_running) {
        /* A hung application cannot revoke itself: it runs on the single MicroPython interpreter thread, and that is
         * the very thread that is stuck, so the container never reaches its own exit path. Before this the "no
         * response" message stayed on the panel until the board was reset. This task is independent of Python, so it
         * performs the revoke and repaints after the message has been readable for a few seconds. */
        if (s_py_hang) {
            const int64_t hang_now = esp_timer_get_time();
            if (hang_since_us == 0) {
                hang_since_us = hang_now;
            } else if ((hang_now - hang_since_us) / 1000 > 8000) {
                ESP_LOGW(TAG, "application unresponsive for 8 s: revoking from the supervisor");
                tg_shell_py_hang(false);
                s_app_revoked = true;
                hang_since_us = 0;
                if (s_page != PAGE_MENU) {
                    s_page = PAGE_MENU;
                }
                s_redraw = true;
            }
        } else {
            hang_since_us = 0;
        }
        /* page transitions requested from other tasks are done here, in the only task
         * that is allowed to draw */
        /* A transition that never finishes locks the whole UI: page requests are only
         * applied while the animation flag is clear, so one stuck animation means the
         * wearer cannot leave the page. Force it to complete instead. */
        if (s_page_anim_on &&
            (esp_timer_get_time() - s_page_anim_us) / 1000 > PAGE_ANIM_MS + 1500) {
            ESP_LOGW(TAG, "animation forced: %s -> %s", k_page_names[s_page],
                     k_page_names[s_page_anim_to]);
            s_page_anim_on = false;
            s_page = s_page_anim_to;
            if (s_target != NULL && tg_disp_fb() != NULL) {
                memcpy((uint16_t *)tg_disp_fb(), s_target,
                       TG_DISP_W * TG_DISP_H * sizeof(uint16_t));
                tg_disp_dirty(0, 0, TG_DISP_W, TG_DISP_H);
            }
            s_redraw = true;
        }
        if (!s_page_anim_on) {
            if (s_ai_page_req) {
                s_ai_abort = false;
                /* remember where the wearer was: waking from settings must return to
                 * settings, not to a fixed page. An app cannot be returned to because
                 * leaving it kills it, so that case falls back to the menu. */
                if (!s_ai_return_valid) {
                    s_ai_return_page = (s_page == PAGE_APP || s_page == PAGE_SPLASH ||
                                        s_page == PAGE_ASSISTANT) ? PAGE_MENU : s_page;
                }
                s_ai_return_valid = false;
                s_ai_page_req = false;
                if (s_page != PAGE_ASSISTANT) {
                    /* No slide here on purpose: a full-frame animation queues SPI
                     * transfers that can stall while the assistant is using audio, and a
                     * stalled transfer freezes the shell task for good. */
                    s_page = PAGE_ASSISTANT;
                    s_redraw = true;
                }
            } else if (s_page_req_on) {
                s_page_req_on = false;
                s_wake_wait_menu = false;
                const tg_page_t to = s_page_req;
                ESP_LOGI(TAG, "page apply %s -> %s", k_page_names[s_page], k_page_names[to]);
                if (s_page != to) {
                    if (to == PAGE_SPLASH) {
                        s_splash_us = esp_timer_get_time();
                        s_splash_hold = 1;
                    } else {
                        s_splash_hold = 0;
                    }
                    if (to == PAGE_GUIDE) {
                        s_guide_step = 0;
                        s_guide_fb = 0;
                    }
                    if (to == PAGE_ASSISTANT || s_page == PAGE_ASSISTANT) {
                        s_page = to;             /* leave the assistant without an animation */
                        s_redraw = true;
                    } else {
                        page_anim_begin(to, 1);
                    }
                }
            }
        }
        if (s_wake_hit) {
            s_wake_hit = false;
            /* Open the assistant directly. The old path went through the menu (revoke
             * app, request menu, then open) to reuse a transition that was known good at
             * the time; with the assistant a native page that detour only added places
             * where the sequence could stall, and the wake word would be recognised yet
             * nothing happened on screen. */
            if (tg_ai_running()) {
                tg_ai_barge_in();          /* speaking: stop and listen again */
                ESP_LOGI(TAG, "wake -> barge in");
            } else {
                assistant_open();
                ESP_LOGI(TAG, "wake -> assistant");
            }
            s_wake_open_ai = false;
            s_wake_wait_menu = false;
        }
        
        /* Take everything that queued up, within a small budget: the sampler can
         * produce several events per wave, and consuming one per tick let the
         * queue fill until gestures were thrown away. */
        for (int burst = 0; burst < 4; burst++) {
            const char *g = tg_input_poll();
            if (g == NULL) {
                break;
            }
            handle_gesture(g);
        }

        /* redraw when something changed, plus once a second for the clock */
        s_anim++;
        const int64_t now = esp_timer_get_time();
        clock_update();

        if (s_page == PAGE_SPLASH && s_splash_out) {
            const int64_t out_ms = (now - s_splash_out_us) / 1000;
            if (out_ms >= SPLASH_OUT_MS) {
                s_splash_out = false;
                /* A factory reset clears the stored settings, and the request then is to be walked through the
                 * gestures again. The boot target alone did not do that: nothing sets it to "guide" on a unit that
                 * was reset from the settings page, so the panel simply came back to the clock. An unfinished
                 * walkthrough means the unit is not set up yet, so that decides the first screen. */
                extern bool tg_net_have_credentials(void);
                /* Nothing stored means the unit has never been provisioned, and provisioning lives in the
                 * walkthrough's first step, so that is the screen to show. */
                const bool no_credentials = !tg_net_have_credentials();
                if (strcmp(s_boot_target, "guide") == 0 || !guide_done_get() || no_credentials) {
                    s_page = PAGE_GUIDE;
                    s_guide_step = strcmp(s_boot_target, "guide") == 0 ? guide_step_get() : 0;
                    if (s_guide_step >= GUIDE_STEPS) {
                        s_guide_step = 0;
                    }
                    s_guide_fb = 0;
                } else {
                    s_page = PAGE_HOME;
                }
                s_redraw = true;
            } else {
                s_redraw = true;      /* animate every tick */
            }
        } else if (s_page == PAGE_SPLASH) {
            const int64_t ms = (now - s_splash_us) / 1000;
            if (s_splash_hold) {
                /* frozen for captures */
            } else if ((ms > SPLASH_TOTAL_MS) && (tg_input_ready() || ms > SPLASH_TOTAL_MS + 1200)) {
                splash_out_begin();
                s_redraw = true;
                continue;
            }
            if (0) {
                if (strcmp(s_boot_target, "guide") == 0) {
                    s_page = PAGE_GUIDE;
                    s_guide_step = 0;
                    s_guide_fb = 0;
                } else {
                    s_page = PAGE_HOME;
                }
            }
            s_redraw = true;
        }
        bool animating = false;

        /* the guide page animates continuously; the menu animates while a page
         * transition is in flight */
        if (s_page == PAGE_GUIDE) {
            s_redraw = true;
        }
        /* Nobody picked the app up yet. The container can be busy finishing the previous app,
         * and giving up after one and a half seconds threw the wearer back to the menu with
         * "no app host took the request" while the old app was still shutting down. Three more
         * seconds are granted, with the old app told to stop, before the request is dropped. */
        if (s_page == PAGE_APP && s_app_req[0] != 0 &&
            (esp_timer_get_time() - s_app_handover_us) > 1500 * 1000) {
            s_app_revoked = true;              /* stop the app that is still running */
            if (++s_app_wait_rounds <= 3) {
                s_app_handover_us = esp_timer_get_time();
        tg_diag_mark(11);      /* handing a python app over */
            } else {
                s_app_wait_rounds = 0;
                s_app_req[0] = 0;
                s_page = PAGE_MENU;
                s_sel = 0;
                s_redraw = true;
                ESP_LOGW(TAG, "no app host took the request after 6 s, back to the menu");
            }
        }
        if (s_toast_until_us != 0) {
            /* animate the fade, then repaint once more so it is erased */
            if (esp_timer_get_time() < s_toast_until_us + 200000) {
                s_redraw = true;
                animating = true;
            } else {
                s_toast_until_us = 0;
                s_redraw = true;
            }
        }
        if (s_page_anim_on) {
            s_redraw = true;
            animating = true;
            static int64_t last_log;
            const int64_t now_a = esp_timer_get_time();
            if (now_a - last_log > 3000000) {
                last_log = now_a;
                ESP_LOGW(TAG, "anim still on page=%s to=%s",
                         k_page_names[s_page], k_page_names[s_page_anim_to]);
            }
        }
        if (s_page == PAGE_MENU) {
            const int64_t since = esp_timer_get_time() - s_arrow_us;
            if (since < (int64_t)ARROW_ANIM_MS * 1000) {
                s_redraw = true;
                animating = true;
            }
        }
        /* One deferred wake-engine rebuild after entering the menu. tg_sr_restart() refuses on its own
         * while a turn is running, so this waits rather than tearing the audio path down mid-turn. */
        if (s_sr_reset_pending) {
            extern bool tg_ai_running(void);
            if (!tg_ai_running()) {
                tg_sr_restart();
                s_sr_reset_pending = false;
                ESP_LOGI(TAG, "wake engine rebuilt on entering the menu");
            }
        }

        if (s_redraw || tg_wall_due() || (now - last_clock) > 1000000) {
            last_clock = now;
            s_redraw = false;
            render();
        }

        /* the zoom finished: hand the app to the python host now, never while the
         * shell is still drawing */
        /* An application the assistant opened on request, done the way the menu does it:
     *
     *   1. leave the assistant with assistant_leave() - the function a right swipe calls;
     *   2. once no animation is running, app_open(entry), the call the menu's confirm gesture makes.
     *
     * The wait matters. app_open() refuses while a page animation is playing, and forcing that
     * guard off (an earlier attempt) broke the native applications: the gallery froze on entry
     * because its own zoom was interrupted halfway. The request simply stays pending here until the
     * screen is still.
     */
    if (s_app_later[0] != 0) {
        extern bool tg_ai_running(void);
        if (!tg_ai_running()) {
            if (s_page == PAGE_ASSISTANT || s_ai_active) {
                assistant_leave();              /* the right-swipe exit */
            } else if (!s_page_anim_on) {
                char id[24];
                snprintf(id, sizeof(id), "%s", s_app_later);
                s_app_later[0] = 0;
                for (int i = 0; i < menu_total(); i++) {
                    if (strcmp(menu_id(i), id) == 0) {
                        s_sel = i;
                        ESP_LOGI(TAG, "assistant open: %s", id);
                        app_open(i);
                        break;
                    }
                }
                extern int tg_sr_paused(void);
                extern void tg_sr_resume(void);
                if (tg_sr_paused()) {
                    tg_sr_resume();
                    ESP_LOGI(TAG, "wake engine resumed after the assistant");
                }
            }
        }
    }

    if (s_ext_open_pending) {
        s_ext_open_pending = false;
        ESP_LOGW(TAG, "handover: console request '%s' page=%d anim=%d", s_ext_open, (int)s_page, s_page_anim_on ? 1 : 0);
        char want[24];
        snprintf(want, sizeof(want), "%s", s_ext_open);
        s_ext_open[0] = 0;
        const int total = menu_total();
        for (int i = 0; i < total; i++) {
            const char *cand = menu_id(i);
            if (cand != NULL && strcmp(cand, want) == 0) {
                s_sel = i;
                s_menu_prev = i;
                /* Do not go through app_open() here.
                 *
                 * app_open() starts a zoom transition and the application only runs once that transition has
                 * finished. From the console that transition was observed to never land ("anim still on
                 * page=home to=app"), the container started anyway, saw the page was not APP and quit within
                 * 200 ms. A console request is a debugging path, not something the wearer performs, so it lands
                 * directly: page becomes APP, the request is queued, and the handover stage below starts Python. */
                if (!entry_is_native(i)) {
                    s_page_anim_on = false;
                    s_anim_since_us = 0;
                    s_page = PAGE_APP;
                    snprintf(s_app_req_pending, sizeof(s_app_req_pending), "%s", want);
                    s_redraw = true;
                } else {
                    app_open(i);
                }
                ESP_LOGW(TAG, "handover: matched '%s' at %d -> page=%d pending='%s'",
                         want, i, (int)s_page, s_app_req_pending);
                break;
            }
        }
    }

    if (s_app_req_pending[0] != 0 && !(s_page == PAGE_APP)) {
        static int64_t last_w;
        if (esp_timer_get_time() - last_w > 1000000) {
            last_w = esp_timer_get_time();
            ESP_LOGW(TAG, "handover waiting: pending='%s' page=%d anim=%d",
                     s_app_req_pending, (int)s_page, s_page_anim_on ? 1 : 0);
        }
    }
    if (!s_page_anim_on && s_app_req_pending[0] != 0 && s_page == PAGE_APP) {
            char id_buf[24];
            snprintf(id_buf, sizeof(id_buf), "%s", s_app_req_pending);
            s_app_req_pending[0] = 0;
            s_app_handover_us = esp_timer_get_time();
            ESP_LOGW(TAG, "stage3 reached: starting '%s'", id_buf);
            tg_shell_request_app(id_buf);
            tg_host_run_app();     /* python only runs from here on */
        }

        /* the transition just finished: act on the gesture it interrupted */
        /* A queued gesture is replayed when the transition ends - except "forward" onto a native application.
     * The wearer waving to open the camera is not asking for a photo, and the same wave onto the recorder
     * could start and stop a recording in one go. */
    if (!s_page_anim_on && s_pending_valid &&
        (s_page == PAGE_CAMERA || s_page == PAGE_GALLERY || s_page == PAGE_RECORDER) &&
        strcmp(s_pending_g, "forward") == 0) {
        s_pending_valid = false;
    }
    if (!s_page_anim_on && s_pending_valid) {
            char g_buf[16];
            snprintf(g_buf, sizeof(g_buf), "%s", s_pending_g);
            s_pending_valid = false;
            handle_gesture(g_buf);
        }
        /* the wallpaper drifts while a page is idle: about 12 fps, cheap enough */
        if (!animating && s_page != PAGE_APP && s_page != PAGE_SPLASH &&
            s_page != PAGE_GUIDE && s_wall_reveal_us != 0) {
            s_redraw = true;                 /* finish the reveal quickly */
        } else if (s_page == PAGE_ASSISTANT) {
            const int64_t now_w = esp_timer_get_time();
            if ((now_w - s_wall_tick_us) > 40000) {   /* 25 fps: orb and text scroll */
                s_wall_tick_us = now_w;
                s_redraw = true;
            }
        } else if (!animating && s_page != PAGE_APP && s_page != PAGE_SPLASH &&
                   s_page != PAGE_GUIDE) {
            const int64_t now_w = esp_timer_get_time();
            if ((now_w - s_wall_tick_us) > 50000) {
                s_wall_tick_us = now_w;
                s_redraw = true;
            }
        }

        /* run the transition at a higher rate than the idle tick */
        vTaskDelay(pdMS_TO_TICKS(animating ? 10 : TICK_MS));
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------ python API */

/* C entry point: the same sequence as the Python one, so the system can start itself
 * when the internal filesystem is empty (a fresh flash, or after a repartition). */
void tg_shell_boot(void)
{
    if (s_running) {
        return;
    }
    tg_disp_open();
    frame_buffers_reserve();
    /* Start on the splash: without this the timestamp stayed 0, the elapsed time
     * looked like hours and the very first frame jumped straight to the home
     * screen - which is why the boot animation had disappeared. */
    s_page = PAGE_SPLASH;
    s_splash_us = esp_timer_get_time();
    s_splash_hold = 0;
    time_cache_load();
    snprintf(s_boot_target, sizeof(s_boot_target), "%s",
             guide_done_get() ? "home" : "guide");
    s_running = true;
    s_redraw = true;
    if (xTaskCreatePinnedToCore(shell_task, "tg_shell", 6144, NULL, 5, &s_task, 1) != pdPASS) {
        s_running = false;
        ESP_LOGE(TAG, "shell task create failed");
        return;
    }
    ESP_LOGI(TAG, "shell started; internal %u free, largest %u, dma %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
}

static mp_obj_t py_start(void)
{
    tg_shell_boot();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_start_obj, py_start);

static mp_obj_t py_stop(void)
{
    s_running = false;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_stop_obj, py_stop);

/* page(name=None) -> current page name; with an argument it switches page */

/* Replay the boot animation (used by the capture tooling and by demos). */
static mp_obj_t py_splash(size_t n_args, const mp_obj_t *args)
{
    const bool hold = (n_args > 0) && mp_obj_is_true(args[0]);
    s_splash_out = false;
    s_page = PAGE_SPLASH;
    if (n_args > 1) {
        /* render at a given progress and freeze: used to capture the animation */
        const int ms = (int)mp_obj_get_int(args[1]);
        s_splash_us = esp_timer_get_time() - (int64_t)ms * 1000;
        s_splash_hold = 1;
    } else {
        s_splash_us = esp_timer_get_time();
        s_splash_hold = hold ? 1 : 0;
    }
    s_redraw = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_splash_obj, 0, 2, py_splash);

static mp_obj_t py_page(size_t n_args, const mp_obj_t *args)
{
    if (n_args >= 1) {
        const char *name = mp_obj_str_get_str(args[0]);
        for (int i = 0; i < PAGE_COUNT; i++) {
            if (strcmp(name, k_page_names[i]) == 0) {
                /* only a request: the shell task owns the framebuffer */
                s_page_req = (tg_page_t)i;
                s_page_req_on = true;
                ESP_LOGI(TAG, "page request %s", name);
                break;
            }
        }
    }
    const char *cur = k_page_names[s_page];
    return mp_obj_new_str(cur, strlen(cur));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_page_obj, 0, 1, py_page);

/* status(key, value) -- keys: wifi, bt, bat */
static mp_obj_t py_status(mp_obj_t key_in, mp_obj_t val_in)
{
    const char *key = mp_obj_str_get_str(key_in);
    const int v = mp_obj_get_int(val_in);
    if (strcmp(key, "wifi") == 0) {
        s_wifi = v;
    } else if (strcmp(key, "bt") == 0) {
        s_bt = v;
    } else if (strcmp(key, "bat") == 0) {
        s_bat = v;
    } else if (strcmp(key, "debug") == 0) {
        s_debug = v;
    } else {
        mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("tg_shell: unknown status key"));
    }
    s_redraw = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_status_obj, py_status);

static mp_obj_t py_info(void)
{
    mp_obj_t dict = mp_obj_new_dict(6);
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_running), mp_obj_new_bool(s_running));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_page),
                      mp_obj_new_str(k_page_names[s_page], strlen(k_page_names[s_page])));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_sel), mp_obj_new_int(s_sel));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_gestures), mp_obj_new_int(s_gesture_count));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_input_ready), mp_obj_new_bool(tg_input_ready()));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_last),
                      mp_obj_new_str((const char *)s_last_gesture, strlen((const char *)s_last_gesture)));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_frames), mp_obj_new_int(s_frames));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_info_obj, py_info);

/* app(state=None) -> True/False; with True the shell hands the screen over */
/* tg_shell.notify(text) - show a banner. The system BLE service and any application can both use it. */
static mp_obj_t py_shell_hang(mp_obj_t on_in)
{
    tg_shell_py_hang(mp_obj_is_true(on_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_shell_hang_obj, py_shell_hang);

static mp_obj_t py_shell_notify(mp_obj_t text_in)
{
    const char *text = mp_obj_str_get_str(text_in);
    tg_shell_notify_push(text);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_shell_notify_obj, py_shell_notify);

static mp_obj_t py_app(size_t n_args, const mp_obj_t *args)
{
    if (n_args >= 1) {
        if (mp_obj_get_int(args[0])) {
            tg_shell_app_begin();
        } else {
            tg_shell_app_end();
        }
    }
    return mp_obj_new_bool(tg_shell_app_active());
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_app_obj, 0, 1, py_app);

/* set_apps([(id, label), ...]) -- what the menu should list */
static mp_obj_t py_set_apps(mp_obj_t list_in)
{
    size_t n = 0;
    mp_obj_t *items = NULL;
    mp_obj_get_array(list_in, &n, &items);
    if (n > MENU_MAX) {
        n = MENU_MAX;
    }
    const char *ids[MENU_MAX];
    const char *labels[MENU_MAX];
    for (size_t i = 0; i < n; i++) {
        size_t m = 0;
        mp_obj_t *pair = NULL;
        mp_obj_get_array(items[i], &m, &pair);
        ids[i] = (m > 0) ? mp_obj_str_get_str(pair[0]) : "";
        labels[i] = (m > 1) ? mp_obj_str_get_str(pair[1]) : ids[i];
    }
    tg_shell_set_apps(ids, labels, NULL, (int)n);
    return mp_obj_new_int((int)n);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_set_apps_obj, py_set_apps);

/* tg_shell.note_error("...") from the container: the Python side reports why an app could not
 * run, and /ctl returns the text. Without this a black page leaves no trace at all. */
static mp_obj_t py_note_error(mp_obj_t text)
{
    const char *s2 = mp_obj_str_get_str(text);
    snprintf(s_app_err, sizeof(s_app_err), "%s", s2 ? s2 : "");
    ESP_LOGW("tg_shell", "app error: %s", s_app_err);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_note_error_obj, py_note_error);

/* Pump the storage queue from the interpreter.
 *
 * An open application runs inside one mp_import_name() call, so the supervisor loop that normally services card
 * requests is not reached at all while the wearer is in an app. The container's frame loop calls this each frame. */
static mp_obj_t py_pump(void)
{
    extern void tg_storage_pump(void);
    tg_storage_pump();
    /* The supervisor loop that owns the idle policy does not run while an application holds the interpreter, so
     * the frame loop asks for it here as well - otherwise the screen never dims while an app is open. */
    idle_policy();
    /* The stall watchdog moved to Python.
     *
     * The system only has two kinds of application - native C ones and MicroPython ones - and only the Python ones
     * can hang in a way this side cannot see. The container therefore decides for itself whether a frame has taken
     * too long, reports it with tg_shell.py_hang(), draws its own "no response" message and lets the wearer leave
     * with a right swipe. A second, independent judge in C only produced disagreements: it revoked applications for
     * gaps that were simply the idle time between two of them. */
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_pump_obj, py_pump);


/* reset_guide() -- make the boot guide appear on the next start */
static mp_obj_t py_reset_guide(void)
{
    nvs_handle_t h;
    if (nvs_open(GUI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "guide_done");
        nvs_commit(h);
        nvs_close(h);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_reset_guide_obj, py_reset_guide);

/* boot_target(page) -- where the splash hands over ("guide" or "home") */
static mp_obj_t py_boot_target(mp_obj_t name_in)
{
    tg_shell_set_boot_target(mp_obj_str_get_str(name_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_boot_target_obj, py_boot_target);

/* request_app(name) -> queue a launch request for the Python host */
static mp_obj_t py_request_app(mp_obj_t name_in)
{
    tg_shell_request_app(mp_obj_str_get_str(name_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_request_app_obj, py_request_app);

/* take_request() -> app name or None */
static mp_obj_t py_take_request(void)
{
    char buf[24];
    if (!tg_shell_take_app_request(buf, sizeof(buf))) {
        return mp_const_none;
    }
    return mp_obj_new_str(buf, strlen(buf));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_take_request_obj, py_take_request);

/* app_event() -> next gesture queued for the app, or None */
static mp_obj_t py_app_event(void)
{
    const char *g = tg_shell_app_event();
    if (g == NULL) {
        return mp_const_none;
    }
    return mp_obj_new_str(g, strlen(g));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_app_event_obj, py_app_event);

/* guide(step=None) -> current step (0-based); with an argument it jumps there.
 * Useful for testing the challenge without walking through every step. */
static mp_obj_t py_guide(size_t n_args, const mp_obj_t *args)
{
    if (n_args >= 1) {
        int step = mp_obj_get_int(args[0]);
        if (step < 0) {
            step = 0;
        }
        if (step >= GUIDE_STEPS) {
            step = GUIDE_STEPS - 1;
        }
        s_guide_step = step;
        s_guide_fb = 0;
        s_redraw = true;
    }
    mp_obj_t t[3] = {
        mp_obj_new_int(s_guide_step),
        mp_obj_new_int(GUIDE_STEPS),
        mp_obj_new_str(k_guide[s_guide_step].hint, strlen(k_guide[s_guide_step].hint)),
    };
    return mp_obj_new_tuple(3, t);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_guide_obj, 0, 1, py_guide);

/* menu_anim(p) -- freeze the page transition at progress p (0..1000) for
 * screenshots; call with -1 to resume live animation. */
static mp_obj_t py_menu_anim(mp_obj_t p_in)
{
    const int p = mp_obj_get_int(p_in);
    s_menu_hold = (p >= 0) ? p : -1;
    s_menu_hold_us = esp_timer_get_time();
    s_redraw = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_menu_anim_obj, py_menu_anim);

/* set_time(epoch) -- set the clock from Python and cache it */
static mp_obj_t py_set_time(mp_obj_t epoch_in)
{
    const int64_t epoch = mp_obj_get_int_truncated(epoch_in);
    struct timeval tv = {.tv_sec = (time_t)epoch, .tv_usec = 0};
    settimeofday(&tv, NULL);
    s_time_valid = true;
    time_cache_save(epoch);
    s_redraw = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_set_time_obj, py_set_time);

/* cached_epoch() -> the epoch the clock resumed from (0 when none) */
static mp_obj_t py_cached_epoch(void)
{
    return mp_obj_new_int(s_cached_valid ? (int)s_cached_epoch : 0);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_cached_epoch_obj, py_cached_epoch);

/* inject(name) -- feed a gesture into the state machine without hardware.
 * Handy for UI work: the host can drive pages deterministically. */
static mp_obj_t py_inject(mp_obj_t name_in)
{
    const char *name = mp_obj_str_get_str(name_in);
    if (!s_running) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_shell: not running"));
    }
    handle_gesture(name);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_inject_obj, py_inject);

/* redraw() -- force a repaint (useful after the caller changed the framebuffer) */
static mp_obj_t py_redraw(void)
{
    s_redraw = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_redraw_obj, py_redraw);

static mp_obj_t py_ai_report(mp_obj_t tool, mp_obj_t reply)
{
    const char *t = mp_obj_str_get_str(tool);
    const char *r = mp_obj_str_get_str(reply);
    snprintf(s_ai_tool, sizeof(s_ai_tool), "%s", t ? t : "");
    if (r != NULL && r[0] != 0) {
        snprintf(s_ai_reply, sizeof(s_ai_reply), "%s", r);
    }
    s_ai_calls++;
    return mp_const_none;
}

static mp_obj_t py_ai_tool(void)
{
    return mp_obj_new_str(s_ai_tool, strlen(s_ai_tool));
}

static mp_obj_t py_ai_reply(void)
{
    return mp_obj_new_str(s_ai_reply, strlen(s_ai_reply));
}

static mp_obj_t py_ai_calls(void)
{
    return mp_obj_new_int(s_ai_calls);
}

static mp_obj_t py_iot_count(void)
{
    return mp_obj_new_int(s_iot_count);
}

static mp_obj_t py_iot_json(void)
{
    return mp_obj_new_str(s_iot_cache, strlen(s_iot_cache));
}

static mp_obj_t py_pc_set(mp_obj_t url_in, mp_obj_t key_in)
{
    tg_shell_pc_set(mp_obj_str_get_str(url_in), mp_obj_str_get_str(key_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_pc_set_obj, py_pc_set);

static mp_obj_t py_pc_url(void)
{
    return mp_obj_new_str(tg_shell_pc_url(), strlen(tg_shell_pc_url()));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_pc_url_obj, py_pc_url);

static mp_obj_t py_pc_key(void)
{
    return mp_obj_new_str(tg_shell_pc_key(), strlen(tg_shell_pc_key()));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_pc_key_obj, py_pc_key);

static mp_obj_t py_ask_set(mp_obj_t text_in)
{
    tg_shell_ask_set(mp_obj_str_get_str(text_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_ask_set_obj, py_ask_set);

static mp_obj_t py_ask_take(void)
{
    const char *t = tg_shell_ask_take();
    return mp_obj_new_str(t, strlen(t));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_ask_take_obj, py_ask_take);

static mp_obj_t py_config_take(void)
{
    const char *t = tg_shell_config_take();
    return mp_obj_new_str(t, strlen(t));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_config_take_obj, py_config_take);



/* ai(state, text): 0 sleep, 1 listening, 2 thinking, 3 speaking. Empty text keeps the
 * current one. Also switches to the assistant page unless state is 0. */
/* Leave the assistant and return to the page it was opened from. The container calls
 * this instead of hard-coding a destination, so waking from settings returns to
 * settings. */
void tg_shell_ai_active_set(bool on)
{
    s_ai_active = on;
}

void tg_shell_ai_dismiss(void)
{
    s_ai_active = false;
    s_ai_state = 0;
    s_ai_text[0][0] = 0;
    s_ai_lines = 0;
    if (s_page == PAGE_ASSISTANT) {
        s_page = s_ai_return_page;
        s_sel = 0;
        s_redraw = true;
    }
}

/* true once the wearer has left the assistant by gesture; clears on read */
static mp_obj_t py_ai_dismiss(void)
{
    tg_shell_ai_dismiss();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_ai_dismiss_obj, py_ai_dismiss);

static mp_obj_t py_ai_abort(void)
{
    const bool a = s_ai_abort;
    s_ai_abort = false;
    return mp_obj_new_bool(a);
}

/* the container marks a turn as running while it is off screen */
static mp_obj_t py_ai_active(mp_obj_t on_in)
{
    s_ai_active = mp_obj_get_int(on_in) != 0;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_ai_active_obj, py_ai_active);
static MP_DEFINE_CONST_FUN_OBJ_0(py_ai_abort_obj, py_ai_abort);

static mp_obj_t py_ai(size_t n_args, const mp_obj_t *args)
{
    if (n_args >= 1) {
        s_ai_state = mp_obj_get_int(args[0]);
        if (n_args >= 2 && mp_obj_is_str(args[1])) {
            ai_set_text(mp_obj_str_get_str(args[1]));
        }
        if (s_ai_state != 0 || (s_page == PAGE_ASSISTANT && tg_ai_running())) {
            s_ai_page_req = true;          /* the shell task performs the transition */
        }
        s_redraw = true;
    }
    return mp_obj_new_int(s_ai_state);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_ai_obj, 0, 2, py_ai);

static mp_obj_t py_ai_level(mp_obj_t v_in)
{
    const int v = mp_obj_get_int(v_in);
    s_ai_level = v < 0 ? 0 : (v > 100 ? 100 : v);
    if (s_page == PAGE_ASSISTANT) {
        s_redraw = true;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_ai_level_obj, py_ai_level);


void tg_host_run_app(void);
static mp_obj_t py_host_run(void)
{
    tg_host_run_app();
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_host_run_obj, py_host_run);

static const mp_rom_map_elem_t tg_shell_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_shell)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&py_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&py_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_page), MP_ROM_PTR(&py_page_obj)},
    {MP_ROM_QSTR(MP_QSTR_splash), MP_ROM_PTR(&py_splash_obj)},
    {MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&py_status_obj)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_redraw), MP_ROM_PTR(&py_redraw_obj)},
    {MP_ROM_QSTR(MP_QSTR_ai), MP_ROM_PTR(&py_ai_obj)},
    {MP_ROM_QSTR(MP_QSTR_ai_abort), MP_ROM_PTR(&py_ai_abort_obj)},
    {MP_ROM_QSTR(MP_QSTR_ai_active), MP_ROM_PTR(&py_ai_active_obj)},
    {MP_ROM_QSTR(MP_QSTR_ai_dismiss), MP_ROM_PTR(&py_ai_dismiss_obj)},
    {MP_ROM_QSTR(MP_QSTR_pc_set), MP_ROM_PTR(&py_pc_set_obj)},
    {MP_ROM_QSTR(MP_QSTR_pc_url), MP_ROM_PTR(&py_pc_url_obj)},
    {MP_ROM_QSTR(MP_QSTR_pc_key), MP_ROM_PTR(&py_pc_key_obj)},
    {MP_ROM_QSTR(MP_QSTR_ask_set), MP_ROM_PTR(&py_ask_set_obj)},
    {MP_ROM_QSTR(MP_QSTR_ask_take), MP_ROM_PTR(&py_ask_take_obj)},
    {MP_ROM_QSTR(MP_QSTR_config_take), MP_ROM_PTR(&py_config_take_obj)},
    {MP_ROM_QSTR(MP_QSTR_ai_level), MP_ROM_PTR(&py_ai_level_obj)},
    {MP_ROM_QSTR(MP_QSTR_inject), MP_ROM_PTR(&py_inject_obj)},
    {MP_ROM_QSTR(MP_QSTR_host_run), MP_ROM_PTR(&py_host_run_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_time), MP_ROM_PTR(&py_set_time_obj)},
    {MP_ROM_QSTR(MP_QSTR_cached_epoch), MP_ROM_PTR(&py_cached_epoch_obj)},
    {MP_ROM_QSTR(MP_QSTR_menu_anim), MP_ROM_PTR(&py_menu_anim_obj)},
    {MP_ROM_QSTR(MP_QSTR_guide), MP_ROM_PTR(&py_guide_obj)},
    {MP_ROM_QSTR(MP_QSTR_app), MP_ROM_PTR(&py_app_obj)},
    {MP_ROM_QSTR(MP_QSTR_show_banner), MP_ROM_PTR(&py_shell_notify_obj)},
    {MP_ROM_QSTR(MP_QSTR_hang), MP_ROM_PTR(&py_shell_hang_obj)},
    {MP_ROM_QSTR(MP_QSTR_app_event), MP_ROM_PTR(&py_app_event_obj)},
    {MP_ROM_QSTR(MP_QSTR_request_app), MP_ROM_PTR(&py_request_app_obj)},
    {MP_ROM_QSTR(MP_QSTR_take_request), MP_ROM_PTR(&py_take_request_obj)},
    {MP_ROM_QSTR(MP_QSTR_reset_guide), MP_ROM_PTR(&py_reset_guide_obj)},
    {MP_ROM_QSTR(MP_QSTR_boot_target), MP_ROM_PTR(&py_boot_target_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_apps), MP_ROM_PTR(&py_set_apps_obj)},
    {MP_ROM_QSTR(MP_QSTR_note_error), MP_ROM_PTR(&py_note_error_obj)},
    {MP_ROM_QSTR(MP_QSTR_pump), MP_ROM_PTR(&py_pump_obj)},
};
static MP_DEFINE_CONST_DICT(tg_shell_globals, tg_shell_globals_table);

const mp_obj_module_t tg_shell_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&tg_shell_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_shell, tg_shell_module);


/* --------------------------- external control API -------------------------- */

/* The control endpoint sends gestures as digits (1 right, 2 left, 3 down, 0 up) because that is what a small
 * numeric API is comfortable with, while handle_gesture() matches words. Without this translation the endpoint
 * answered ok=1 gesture_ok=1 and nothing on screen moved. */
static const char *tg_gest_name(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    if (name[1] == 0) {
        switch (name[0]) {
        case '1': return "right";
        case '2': return "left";
        case '3': return "down";
        case '0': return "up";
        default: break;
        }
    }
    return name;
}

bool tg_shell_inject(const char *name)
{
    if (!s_running || name == NULL) {
        return false;
    }
    handle_gesture(tg_gest_name(name));
    s_redraw = true;
    return true;
}

/* Inject one gesture as if the sensor had reported it. Used by the console to exercise a
 * page without waving at the glasses. */
void tg_shell_gesture(const char *gesture)
{
    if (!s_running || gesture == NULL || gesture[0] == 0) {
        return;
    }
    handle_gesture(tg_gest_name(gesture));
}

bool tg_shell_set_page(const char *name)
{
    tg_shell_activity("page");
    if (!s_running || name == NULL) {
        return false;
    }
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (strcmp(name, k_page_names[i]) == 0) {
            /* Entering the assistant by name starts a turn, exactly like the menu entry does:
             * the wearer asked for speech recognition to begin on entering the app. */
            if ((tg_page_t)i == PAGE_ASSISTANT) {
                assistant_open();
                return true;
            }
            /* The three native pages own their state: setting the page without opening the
             * application left tg_app_draw() returning early while the previous page's pixels stayed on
             * the panel, so "GET /ctl?page=camera" showed the clock instead of the camera. */
            /* Only (re)open the native application when the page actually changes: the phone repeats
             * "/ctl?page=camera" while its camera screen is open, and re-opening reset the viewfinder state
             * underneath a running capture (the second recording then lost its audio). */
            if (s_page != (tg_page_t)i) {
                if ((tg_page_t)i == PAGE_CAMERA) {
                    tg_app_open(TG_APP_CAMERA);
                } else if ((tg_page_t)i == PAGE_GALLERY) {
                    tg_app_open(TG_APP_GALLERY);
                } else if ((tg_page_t)i == PAGE_RECORDER) {
                    tg_app_open(TG_APP_RECORDER);
                }
            }
            /* Leaving the assistant page must stop the turn: an external page change used to
             * leave the assistant listening with the microphone held, so the wake word went
             * unanswered from then on. */
            if (s_page == PAGE_ASSISTANT && (tg_page_t)i != PAGE_ASSISTANT) {
                tg_ai_cancel();
                s_ai_abort = true;
                s_ai_active = false;
                s_ai_state = 0;
            }
            s_page = (tg_page_t)i;
            s_sel = 0;
            if (s_page == PAGE_SPLASH) {
                s_splash_us = esp_timer_get_time();
                s_splash_hold = 1;   /* replay on request: stay on the splash */
            } else {
                s_splash_hold = 0;
            }
            if (s_page == PAGE_GUIDE) {
                s_guide_step = 0;
                s_guide_fb = 0;
            }
            s_redraw = true;
            return true;
        }
    }
    return false;
}

int tg_shell_selection(void)
{
    return s_sel;
}

int tg_shell_slots(void)
{
    return menu_total();
}

bool tg_shell_running(void)
{
    return s_running;
}

/* ---- app hand-off ------------------------------------------------------- */

void tg_shell_mark_guide_done(void)
{
    guide_done_set();
}


/* ------------------------------------------------------ assistant ask text */
/* The control API can drop a prompt here, which lets the assistant pipeline be tested
 * without speaking. Written by the httpd task, read by the shell task, so it swaps
 * between two full buffers instead of sharing one. */
#define ASK_MAX 384
static char s_ask_buf[2][ASK_MAX];
static volatile int s_ask_live;
static volatile bool s_ask_ready;


/* Config text handed to the container, which does the file write: touching the
 * MicroPython VFS from the httpd task is not safe, so C only carries the bytes. */
static char s_cfg_buf[2][512];
static volatile int s_cfg_live;
static volatile bool s_cfg_ready;

void tg_shell_wake_enable(bool on);
void tg_shell_config_set(const char *text)
{
    const int slot = 1 - s_cfg_live;
    int i = 0;
    for (; text[i] != 0 && i < 511; i++) {
        s_cfg_buf[slot][i] = text[i];
    }
    s_cfg_buf[slot][i] = 0;
    s_cfg_live = slot;
    s_cfg_ready = true;
}

const char *tg_shell_config_take(void)
{
    static char out[512];
    out[0] = 0;
    if (!s_cfg_ready) {
        return out;
    }
    s_cfg_ready = false;
    snprintf(out, sizeof(out), "%s", s_cfg_buf[s_cfg_live]);
    return out;
}

void tg_shell_ask_set(const char *text)
{
    const int slot = 1 - s_ask_live;
    int i = 0;
    for (; text[i] != 0 && i < ASK_MAX - 1; i++) {
        s_ask_buf[slot][i] = text[i];
    }
    s_ask_buf[slot][i] = 0;
    s_ask_live = slot;              /* publish */
    s_ask_ready = true;
}

/* Returns the pending prompt and clears it, or an empty string. */
const char *tg_shell_ask_take(void)
{
    static char out[ASK_MAX];
    out[0] = 0;
    if (!s_ask_ready) {
        return out;
    }
    s_ask_ready = false;
    snprintf(out, sizeof(out), "%s", s_ask_buf[s_ask_live]);
    return out;
}



/* Publish the ids of the Python applications on the card. The console cannot otherwise name one
 * to open, and a black page with no id to test against is untraceable. */
int tg_shell_app_ids(const char **out, int max)
{
    int n = 0;
    for (int i = 0; i < s_app_count && n < max; i++) {
        out[n++] = s_app_id[i];
    }
    return n;
}

const char *tg_shell_app_error(void)
{
    /* The console pastes this into JSON. A Python exception repr contains double quotes, which made /ctl a
     * malformed document whenever an application failed to load - so the text is flattened to single quotes
     * here, at the only place it leaves the module. */
    for (char *q = s_app_err; *q != 0; q++) {
        if (*q == '"') {
            *q = '\'';
        } else if ((unsigned char)*q < 0x20) {
            *q = ' ';
        }
    }
    return s_app_err;
}

/* Open a Python application by its id from any task: used by the console API, and the same path
 * the menu uses, so a remote test exercises what the wearer would do. */

/* Open an application by the name the wearer used, or by its id.
 *
 * The menu already holds the labels the wearer sees ("AI 助手", "相机", "相册", "录音", "设置", and the
 * applications on the card by their own names), so resolving here keeps one copy of that list instead
 * of teaching the assistant a second one. Exact label, then id, then a containment match (so "坏苹果"
 * finds "坏苹果" and "相机" finds "相机"). Returns 0 on success, -1 when nothing matches.
 */

/* Resolve a name the wearer used to a menu id, without opening anything. The assistant needs this to
 * defer the open until its turn is finished: it can look up the id straight away and open the
 * application later, when nothing else is running. */

/* Switch from one native page to another (camera -> gallery), for a gesture inside a native app.
 * Closes the current page first so the audio/camera side is torn down the same way a normal exit does. */
int tg_shell_show_native(const char *id)
{
    if (id == NULL) {
        return 0;
    }
    for (int i = 0; i < menu_total(); i++) {
        const char *mid = menu_id(i);
        if (mid == NULL || strcmp(mid, id) != 0) {
            continue;
        }
        if (s_page == PAGE_CAMERA || s_page == PAGE_GALLERY || s_page == PAGE_RECORDER) {
            tg_app_close();
            page_anim_settle();
        }
        app_open(i);
        return 1;
    }
    return 0;
}

bool tg_shell_app_id_by_name(const char *name, char *out, size_t cap)
{
    if (name == NULL || name[0] == 0 || out == NULL || cap == 0) {
        return false;
    }
    const int total = menu_total();
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < total; i++) {
            const char *label = menu_label(i);
            const char *id = menu_id(i);
            bool hit = false;
            if (pass == 0 && label != NULL) {
                hit = (strcmp(label, name) == 0);
            } else if (pass == 1) {
                hit = (strcmp(id, name) == 0);
            } else if (pass == 2 && label != NULL) {
                hit = (strstr(label, name) != NULL) || (strstr(name, label) != NULL);
            }
            if (hit) {
                snprintf(out, cap, "%s", id);
                return true;
            }
        }
    }
    return false;
}

int tg_shell_open_app_by_name(const char *name)
{
    if (name == NULL || name[0] == 0) {
        return -1;
    }
    const int total = menu_total();
    for (int i = 0; i < total; i++) {
        const char *label = menu_label(i);
        if (label != NULL && strcmp(label, name) == 0) {
            return tg_shell_open_app(menu_id(i)) ? 0 : -1;
        }
    }
    for (int i = 0; i < total; i++) {
        if (strcmp(menu_id(i), name) == 0) {
            return tg_shell_open_app(name) ? 0 : -1;
        }
    }
    for (int i = 0; i < total; i++) {
        const char *label = menu_label(i);
        if (label != NULL && (strstr(label, name) != NULL || strstr(name, label) != NULL)) {
            return tg_shell_open_app(menu_id(i)) ? 0 : -1;
        }
    }
    return -1;
}


/* Open this application as soon as it is safe: the shell loop performs the open itself, and
 * only while no assistant turn is running. */
bool tg_shell_open_app_later(const char *id)
{
    if (id == NULL || id[0] == 0) {
        return false;
    }
    snprintf(s_app_later, sizeof(s_app_later), "%s", id);
    return true;
}

bool tg_shell_open_app(const char *id)
{
    if (!s_running || id == NULL || id[0] == 0) {
        return false;
    }
    for (int i = MENU_BUILTIN; i < menu_total(); i++) {
        if (strcmp(menu_id(i), id) == 0) {
            app_open(i);
            /* Report what actually happened. app_open() used to be able to return without opening
             * anything (an animation in flight), and callers that trusted the boolean told the
             * wearer the tool had succeeded while the screen never changed. */
            for (int k = 0; k < 20 && s_page == PAGE_APP; k++) {
                break;
            }
            return (s_page == PAGE_APP) || (s_app_req_pending[0] != 0) ||
                   (s_page_anim_to == PAGE_APP);
        }
    }
    return false;
}

void tg_shell_set_apps(const char **ids, const char **labels, const char **vers, int count)
{
    if (count == 0 && s_app_count > 0) {
        /* keep the previous list unless the emptiness persists */
        const int64_t now_us = esp_timer_get_time();
        if (s_apps_empty_us == 0) {
            s_apps_empty_us = now_us;
            return;
        }
        if ((now_us - s_apps_empty_us) < 5000000) {
            return;
        }
    }
    s_apps_empty_us = 0;
    if (count > MENU_MAX) {
        count = MENU_MAX;
    }
    for (int i = 0; i < count; i++) {
        snprintf(s_app_id[i], sizeof(s_app_id[i]), "%s", ids[i]);
        snprintf(s_app_label[i], sizeof(s_app_label[i]), "%s", labels[i]);
        snprintf(s_app_ver[i], sizeof(s_app_ver[i]), "%s", (vers != NULL) ? vers[i] : "");

        /* The icon travels with the package, already converted: read it once so drawing never touches the
         * card, and never downgrade a good one - the list is published more than once per boot and the
         * second read can fail while the card is busy. */
        if (s_icon_id[i][0] != 0 && strcmp(s_icon_id[i], ids[i]) == 0 && s_app_icon_ok[i]) {
            continue;
        }
        char icon_path[72];
        snprintf(icon_path, sizeof(icon_path), "/sd/apps/%s/icon.tgi", ids[i]);
        /* tg_storage_read_file() is a string reader: it answers cap-1 bytes and appends a NUL, so read into
         * a scratch buffer one byte wider and copy the exact length out. */
        static char icon_scratch[6 + TG_ICON_BYTES + TG_ICON_MASK + 8];   /* +8: the reader answers cap-1 */
        s_icons_tried++;
        const int got = tg_storage_read_file(icon_path, icon_scratch, (int)sizeof(icon_scratch) - 1);
        const unsigned char *raw = (const unsigned char *)icon_scratch;
        if (got != 6 + TG_ICON_BYTES + TG_ICON_MASK ||
            raw[0] != 'T' || raw[1] != 'G' || raw[2] != 'I' || raw[3] != '1' ||
            raw[4] != TG_ICON_PX || raw[5] != TG_ICON_PX) {
            continue;                    /* no icon (or an old one): the drawn glyph is used instead */
        }
        if (s_app_icon[i] == NULL) {
            s_app_icon[i] = heap_caps_malloc(TG_ICON_BYTES, MALLOC_CAP_SPIRAM);
        }
        if (s_app_icon_mask[i] == NULL) {
            s_app_icon_mask[i] = heap_caps_malloc(TG_ICON_MASK, MALLOC_CAP_SPIRAM);
        }
        if (s_app_icon[i] == NULL || s_app_icon_mask[i] == NULL) {
            continue;
        }
        memcpy(s_app_icon[i], raw + 6, TG_ICON_BYTES);
        memcpy(s_app_icon_mask[i], raw + 6 + TG_ICON_BYTES, TG_ICON_MASK);
        s_app_icon_ok[i] = 1;
        snprintf(s_icon_id[i], sizeof(s_icon_id[i]), "%s", ids[i]);
        s_icons_loaded++;
        ESP_LOGI(TAG, "icon loaded for %s (%dx%d, masked)", ids[i], TG_ICON_PX, TG_ICON_PX);
    }
    s_app_count = count;
    ESP_LOGI(TAG, "apps published: %d (menu total %d)", count, count + MENU_BUILTIN);
    if (s_sel >= menu_total()) {
        s_sel = 0;
    }
    s_redraw = true;
}

void tg_shell_set_boot_target(const char *page)
{
    snprintf(s_boot_target, sizeof(s_boot_target), "%s", page ? page : "home");
}

/* ---- board start-up ------------------------------------------------------
 * Called from MICROPY_ESP_IDF_ENTRY before the MicroPython task exists, so the
 * screen comes alive in about a second and keeps working whatever Python does
 * later. The port's own start-up (NVS init, flash size) runs first. */
void boardctrl_startup(void);

void tgos_board_startup(void)
{
    boardctrl_startup();

    tg_disp_open();
    shell_nvs_ready();
    time_cache_load();
    snprintf(s_boot_target, sizeof(s_boot_target), "%s",
             guide_done_get() ? "home" : "guide");

    s_page = PAGE_SPLASH;
    s_splash_us = esp_timer_get_time();
    s_splash_hold = 0;
    s_running = true;
    s_redraw = true;
    if (xTaskCreatePinnedToCore(shell_task, "tg_shell", 6144, NULL, 5, &s_task, 1) != pdPASS) {
        s_running = false;
        ESP_LOGE(TAG, "shell task create failed at boot");
    } else {
        ESP_LOGI(TAG, "shell started from C before python");
    }
}

void tg_shell_app_begin(void)
{
    s_app_head = s_app_tail = 0;
    s_app_revoked = false;
    /* BISECT: the frame-clock reset added in the same round as the 404 change is reverted to test whether it
     * is what broke application opening. */
    s_py_hang = false;            /* a new application is by definition not hung */
    /* No drawing here: this runs on the MicroPython thread, and clearing the
     * panel from it meant two tasks driving SPI at once. The first frame comes
     * from the app itself. */
    s_page = PAGE_APP;
    s_redraw = false;
}

void tg_shell_app_end(void)
{
    /* Do not jump the UI anywhere: leaving an app is the shell's decision (it
     * already moved to the menu). Only make sure the next paint happens and the
     * cached menu background is not the app's pixels. */
    s_menu_bg_ok = false;
    s_redraw = true;
}

/* Self-test for the frame watchdog.
 *
 * A real hang cannot be produced on demand without shipping a deliberately broken application, and driving the
 * application open path from the console proved unreliable. This exercises the actual decision instead: it rewinds
 * the last-frame stamp by five seconds, calls the same heartbeat the frame loop calls, and reports what it decided.
 * No application must be open, because a positive result revokes whatever is on screen.
 */
bool tg_shell_watchdog_selftest(bool *stalled, bool *revoked)
{
    const int64_t saved = s_last_frame_us;
    s_last_frame_us = esp_timer_get_time() - 5000000;
    const bool ok = tg_shell_frame_heartbeat();
    if (!ok) {
        s_app_revoked = true;
    }
    if (stalled) {
        *stalled = !ok;
    }
    if (revoked) {
        *revoked = s_app_revoked;
    }
    /* the simulated stall must not linger into the next real frame */
    s_last_frame_us = saved;
    return !ok;
}

bool tg_shell_app_active(void)
{
    /* false as soon as the shell starts leaving, even while the exit animation
     * is still playing: the host must stop drawing at that point. */
    return (s_page == PAGE_APP) && !s_app_revoked;
}

/* Pop one pending gesture for the app (NULL when the queue is empty). */

/* Runs the python app container exactly once, in the MicroPython task. */
static volatile bool s_host_scheduled;



/* Keep the text of a failure raised by the Python side. There is no serial cable on the wearer's
 * desk, and a black page with no explanation cannot be diagnosed from the console at all. */
static void app_note_exception(mp_obj_t exc)
{
    s_app_err[0] = 0;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) != 0) {
        snprintf(s_app_err, sizeof(s_app_err), "exception while reporting the exception");
        return;
    }
    if (mp_obj_is_exception_instance(exc)) {
        const mp_obj_exception_t *e = (const mp_obj_exception_t *)MP_OBJ_TO_PTR(exc);
        snprintf(s_app_err, sizeof(s_app_err), "%s", mp_obj_get_type_str(exc));
        if (e->args != NULL && e->args->len > 0) {
            for (size_t i = 0; i < e->args->len && i < 2; i++) {
                mp_obj_t a = e->args->items[i];
                if (mp_obj_is_str(a)) {
                    const char *txt = mp_obj_str_get_str(a);
                    const size_t used = strlen(s_app_err);
                    snprintf(s_app_err + used, sizeof(s_app_err) - used, ": %s", txt);
                }
            }
        }
    } else if (mp_obj_is_str(exc)) {
        snprintf(s_app_err, sizeof(s_app_err), "%s", mp_obj_str_get_str(exc));
    }
    nlr_pop();
}



static mp_obj_t py_host_entry(mp_obj_t unused)
{
    (void)unused;
    s_host_scheduled = false;
    ESP_LOGI("tg_shell", "host entry running");
    /* Importing runs the container's module body in the VM task; it returns as soon
     * as the app is gone, so the interpreter goes back to idling. */
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_import_name(MP_QSTR_tgos_host, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
        nlr_pop();
    } else {
        mp_obj_t exc = MP_OBJ_FROM_PTR(nlr.ret_val);
        mp_obj_print_exception(&mp_plat_print, exc);
        /* The console has no serial cable, so the failure is also kept here: a black screen with
         * no explanation is the worst possible report, and /ctl now returns this text. */
        s_app_err[0] = 0;
        nlr_buf_t nlr2;
        if (nlr_push(&nlr2) == 0) {
            if (mp_obj_is_exception_instance(exc)) {
                const mp_obj_exception_t *e = (const mp_obj_exception_t *)MP_OBJ_TO_PTR(exc);
                snprintf(s_app_err, sizeof(s_app_err), "%s", mp_obj_get_type_str(exc));
                if (e->args != NULL && e->args->len > 0) {
                    for (size_t i = 0; i < e->args->len && i < 2; i++) {
                        mp_obj_t a = e->args->items[i];
                        if (mp_obj_is_str(a)) {
                            const char *txt = mp_obj_str_get_str(a);
                            size_t used = strlen(s_app_err);
                            snprintf(s_app_err + used, sizeof(s_app_err) - used, ": %s", txt);
                        }
                    }
                }
            } else if (mp_obj_is_str(exc)) {
                snprintf(s_app_err, sizeof(s_app_err), "%s", mp_obj_str_get_str(exc));
            }
            nlr_pop();
        } else {
            snprintf(s_app_err, sizeof(s_app_err), "exception while reporting the exception");
        }
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_host_entry_obj, py_host_entry);

/* Called from the shell task once a python app has been granted the screen. The
 * interpreter is idle in its REPL then, and its event poll runs this callable. */
void tg_host_run_app(void)
{
    if (s_host_scheduled) {
        return;
    }
    s_host_scheduled = true;
    const bool ok = mp_sched_schedule(MP_OBJ_FROM_PTR(&py_host_entry_obj), mp_const_none);
    ESP_LOGI("tg_shell", "host scheduled: %d", (int)ok);
    if (!ok) {
        s_host_scheduled = false;
    }
}


/* The MicroPython task's idle state. Called by the port after boot.py; it never
 * returns. Waiting here instead of in the REPL is what makes the app handover
 * deterministic: the request is noticed on the next 20 ms tick, not whenever the
 * REPL happens to pump the scheduler. */
static volatile bool s_repl_break;

/* Maintenance hatch: the supervisor leaves the idle loop and hands the task back to
 * the port, which then runs the REPL - the only way to deploy files over serial once
 * the supervisor owns the task. Reachable from the HTTP control API. */
void tg_shell_repl_break(void)
{
    s_repl_break = true;
}

bool tgos_supervisor_run(void)
{
    ESP_LOGI(TAG, "supervisor: idle (C runtime, python only for apps)");
    ESP_LOGI(TAG, "pc link: starting task (after network delay)");
    tg_shell_pc_link_start();
    for (;;) {
        if (s_repl_break) {
            ESP_LOGW(TAG, "supervisor: handing the task back to the REPL");
            return false;
        }
        if (s_app_req[0] != 0) {
            ESP_LOGI(TAG, "supervisor: starting the container (resident)");
            nlr_buf_t nlr;
            if (nlr_push(&nlr) == 0) {
                mp_import_name(MP_QSTR_tgos_host, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
                nlr_pop();
            } else {
                mp_obj_t exc = MP_OBJ_FROM_PTR(nlr.ret_val);
                mp_obj_print_exception(&mp_plat_print, exc);
                app_note_exception(exc);
            }
            if (s_app_req[0] != 0) {
                /* nobody consumed it: never retry in a tight loop */
                ESP_LOGW(TAG, "supervisor: request '%s' left unconsumed", s_app_req);
                s_app_req[0] = 0;
                s_app_revoked = true;
            }
            continue;
        }
        mp_handle_pending(true);
        /* The console asks for card files; only this task may touch the interpreter's
         * VFS, so the request is serviced here, in the idle state. */
        tg_storage_service();
        /* Start the BLE service from the interpreter task, not from the C boot task.
         *
         * The application-level BLE path works on this board and lives here; the C boot path got HCI timeouts on
         * every attempt. Rather than guess at the plumbing difference, the service is started from the same task the
         * working path uses, once the board has settled. */
        {
            /* Retry until the radio answers: the first attempts fail while the C5 link is still coming up, which
             * is the same too-early problem that defeated the C version. */
            static int ble_tries;
            /* TEMPORARY experiment: with the BLE start hook disabled, do applications open again? */
            if (!s_ble_adv_want) {
                /* switching off is done here too, on the task that owns the interpreter */
                if (s_ble_adv_up) {
                    nlr_buf_t nlr_off;
                    if (nlr_push(&nlr_off) == 0) {
        /* Pump the computer link while we are idle: the module keeps its own schedule and never blocks, so a slow or
         * absent PC costs one non-blocking connect attempt every few seconds and nothing else. */
        {
            static mp_obj_t s_pc_pump;
            static int64_t s_pc_next_us;
            if (s_pc_pump == MP_OBJ_NULL) {
                mp_obj_t mod = mp_import_name(MP_QSTR_tg_pc_link, mp_const_none, MP_OBJ_NULL);
                s_pc_pump = mp_load_attr(mod, MP_QSTR_pump);
            }
            if (s_pc_pump != MP_OBJ_NULL) {
                const int64_t pc_now = esp_timer_get_time();
                if (pc_now >= s_pc_next_us) {
                    mp_call_function_0(s_pc_pump);
                    s_pc_next_us = pc_now + 120000;   /* pump often; the module paces its own polling */
                }
            }
        }
                        mp_obj_t mod = mp_import_name(MP_QSTR_tg_ble_svc, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
                        (void)mp_call_function_0(mp_load_attr(mod, MP_QSTR_stop));
                        nlr_pop();
                    } else {
                        mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr_off.ret_val));
                    }
                    s_ble_adv_up = false;
                    ESP_LOGW(TAG, "resident ble advertising stopped");
                }
            } else if (!s_ble_adv_up && s_ble_hw_ready && esp_timer_get_time() >= s_ble_adv_next_us) {
                ble_tries++;
                s_ble_adv_next_us = esp_timer_get_time() + 5000000;       /* 5 s apart: the C5 link needs time to settle */
                /* measured - with the service disabled the application BLE path works again */
                nlr_buf_t nlr;
                if (nlr_push(&nlr) == 0) {
                    mp_obj_t mod = mp_import_name(MP_QSTR_tg_ble_svc, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
                    mp_obj_t ok = mp_call_function_0(mp_load_attr(mod, MP_QSTR_start));
                    const bool started = mp_obj_is_true(ok);
                    nlr_pop();
                    if (started) {
                        /* start() only answers true after the advertisement was accepted, and the "sticky _ble"
                         * bug that used to make it answer true without doing anything is fixed in the service, so
                         * the return value is the honest signal. The extra state query that used to live here was
                         * wrong: the module reports "off" until the GATT server raises its own event, which made a
                         * working advertisement look like a failure and kept the retry loop spinning. */
                        ESP_LOGI(TAG, "resident ble advertising is up (attempt %d)", ble_tries);
                        s_ble_adv_up = true;
                    } else {
                        ESP_LOGW(TAG, "ble advertising not up yet (attempt %d), retrying", ble_tries);
                    }
                } else {
                    mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr.ret_val));
                }
            }
        }
        /* A page animation that never ends blocks every application open (app_open returns early while
         * s_page_anim_on). Nothing legitimately takes more than a couple of seconds, so a stale flag is cleared
         * here instead of silently refusing every launch. */
        /* An application whose handover never lands must not be lost: the page is already APP, so if a pending
         * request has been waiting for more than two seconds the animation is cleared and the host is started by the
         * normal stage below on the next iteration. Measured symptom this fixes: "anim still on page=app to=app"
         * and every subsequent launch refused. */
        if (s_app_req_pending[0] != 0 && s_page == PAGE_APP &&
            (esp_timer_get_time() - s_app_handover_us) > 2000000 && s_page_anim_on) {
            ESP_LOGW(TAG, "%d ms with a pending app and a stuck animation; clearing it",
                     (int)((esp_timer_get_time() - s_app_handover_us) / 1000));
            /* settle, do not merely clear the flag: settling also moves the page to the animation's target,
             * which is the whole point. Clearing the flag alone leaves the page where it started, so the handover
             * that follows never sees PAGE_APP and the application quits a moment after starting. */
            page_anim_settle();
            s_anim_since_us = 0;
        }
        if (s_page_anim_on && s_anim_since_us != 0 &&
            (esp_timer_get_time() - s_anim_since_us) > 2000000) {
            ESP_LOGW(TAG, "settling a stale page animation (%d ms)", (int)((esp_timer_get_time() - s_anim_since_us) / 1000));
            page_anim_settle();
            s_anim_since_us = 0;
        }
        {
            static int64_t last_tick;
            if (esp_timer_get_time() - last_tick > 2000000) {
                last_tick = esp_timer_get_time();
                ESP_LOGI(TAG, "loop tick: page=%d anim=%d pending='%s'", (int)s_page, s_page_anim_on ? 1 : 0, s_app_req_pending);
            }
        }
        idle_policy();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return false;
}

/* Idle policy: an always-on screen, not a dark one.
 *
 * Called from the supervisor loop when nothing is open and from the application frame loop while something is, so
 * the behaviour is the same in both states. The backlight cannot be controlled on this board, so "asleep" is drawn
 * rather than switched: home page (it shows the clock) plus every pixel dimmed on its way to the panel.
 */
static void idle_policy(void)
{
    /* No idle dimming and no idle page switch.
     *
     * The wearer films with the device, and mid-recording the screen dimmed to a quarter and sometimes jumped back to
     * the clock - it looked like a fault. The panel now stays at full brightness on whatever page is in use. */
    static bool restored;
    if (!restored) {
        restored = true;
        extern void tg_display_set_dim(int pct);
        tg_display_set_dim(100);
    }
}

void tg_shell_request_app(const char *name)
{
    tg_shell_touch_activity();
    snprintf(s_app_req, sizeof(s_app_req), "%s", name ? name : "");
    s_app_wait_rounds = 0;
    /* A new app replaces the one on screen: tell the running one to stop so the container can
     * come back for the new request instead of finishing the old app first. */
    s_app_revoked = true;
}

/* Open an application by id from outside the shell (the console's ?app=).
 *
 * Threading matters here: the console runs on the HTTP task, and the shell's drawing and page state belong to the
 * shell task. Calling into the menu directly from the request handler ran render() on the wrong task (the board
 * stopped answering). So this only posts the id; the shell picks it up at the top of its next iteration, through
 * exactly the same path as choosing the entry by hand.
 *
 * Returns false when the id matches nothing in the menu.
 */
bool tg_shell_open_app_by_id(const char *id)
{
    if (id == NULL || id[0] == 0) {
        return false;
    }
    bool found = false;
    const int total = menu_total();
    for (int i = 0; i < total; i++) {
        const char *cand = menu_id(i);
        if (cand != NULL && strcmp(cand, id) == 0) {
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    snprintf(s_ext_open, sizeof(s_ext_open), "%s", id);
    s_ext_open_pending = true;
    return true;
}

/* Copy the pending request into buf and clear it. Returns false when none. */
bool tg_shell_take_app_request(char *buf, size_t len)
{
    if (s_app_req[0] == 0) {
        return false;
    }
    snprintf(buf, len, "%s", s_app_req);
    s_app_req[0] = 0;
    return true;
}

const char *tg_shell_app_event(void)
{
    if (s_app_tail == s_app_head) {
        return NULL;
    }
    static char out[16];
    snprintf(out, sizeof(out), "%s", s_app_q[s_app_tail]);
    s_app_tail = (s_app_tail + 1) % APP_Q;
    return out;
}


void tg_shell_state(int *page_index, int *guide_step, int *volume)
{
    if (page_index) {
        *page_index = (int)s_page;
    }
    if (guide_step) {
        *guide_step = s_guide_step;
    }
    if (volume) {
        *volume = s_volume;
    }
}


int tg_shell_frames(void)
{
    return s_frames;
}

int tg_shell_stack_free(void)
{
    if (s_task == NULL) {
        return -1;
    }
    return (int)uxTaskGetStackHighWaterMark(s_task) * (int)sizeof(StackType_t);
}
