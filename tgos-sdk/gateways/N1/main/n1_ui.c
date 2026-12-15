/* TGOS N1 OLED UI (SSD1306 128x64).
 *
 * Pages (auto carousel, horizontal slide transition):
 *   Clock   - big seven-segment time, date/weekday, device count + TG Home link state
 *   Weather - current temperature, condition, humidity, wind (wttr.in, plain HTTP)
 *   Devices - up to 4 child cards with online dots, +N more
 *   Network - WiFi SSID/IP/RSSI, gateway link state
 *
 * The renderer keeps its own 8x128 page framebuffer and only sends frames to the panel when
 * the pixels actually changed. Drawing is done with small primitives so the UI stays crisp
 * on the monochrome 128x64 display without pulling in a graphics library.
 */
#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "n1_ui.h"
#include "ssd1306.h"
#include "tg_font5x7.h"

#define UI_W 128
#define UI_H 64
#define FB_BYTES (8 * 128)

#define PAGE_CLOCK   0
#define PAGE_WEATHER 1
#define PAGE_DEVICES 2
#define PAGE_NETWORK 3
#define PAGE_COUNT   4

#define BOOT_MS        2200
#define CLOCK_MS       7000
#define WEATHER_MS     5000
#define DEVICES_MS     5000
#define NETWORK_MS     5000
#define TICK_MS        80
#define SLIDE_STEP_MS  25
#define SLIDE_COLS     16

static const char *TAG = "n1_ui";

typedef uint8_t fb_t[8][128];

static fb_t s_fb;       /* last pixels pushed to the panel */
static fb_t s_tmp;      /* page being rendered */
static fb_t s_from;     /* slide source */
static fb_t s_target;   /* slide destination */
static fb_t s_slide;    /* slide frame */

static int s_sda, s_scl, s_addr;

/* ------------------------------------------------------------------ primitives */

static void fb_clear(fb_t fb)
{
    memset(fb, 0, FB_BYTES);
}

static inline void fb_px(fb_t fb, int x, int y, bool on)
{
    if ((unsigned)x >= UI_W || (unsigned)y >= UI_H) {
        return;
    }
    const uint8_t mask = (uint8_t)(1u << (y & 7));
    if (on) {
        fb[y >> 3][x] |= mask;
    } else {
        fb[y >> 3][x] &= (uint8_t)~mask;
    }
}

static void fb_hline(fb_t fb, int x0, int x1, int y, bool on)
{
    for (int x = x0; x <= x1; x++) {
        fb_px(fb, x, y, on);
    }
}

static void fb_vline(fb_t fb, int x, int y0, int y1, bool on)
{
    for (int y = y0; y <= y1; y++) {
        fb_px(fb, x, y, on);
    }
}

static void fb_rect(fb_t fb, int x, int y, int w, int h, bool on)
{
    fb_hline(fb, x, x + w - 1, y, on);
    fb_hline(fb, x, x + w - 1, y + h - 1, on);
    fb_vline(fb, x, y, y + h - 1, on);
    fb_vline(fb, x + w - 1, y, y + h - 1, on);
}

static void fb_fill(fb_t fb, int x, int y, int w, int h, bool on)
{
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            fb_px(fb, xx, yy, on);
        }
    }
}

/* Rounded rectangle fill (radius r, 0..4). */
static void fb_rrect_fill(fb_t fb, int x, int y, int w, int h, int r, bool on)
{
    if (r <= 0) {
        fb_fill(fb, x, y, w, h, on);
        return;
    }
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            int dx = x + r - xx;
            if (dx < 0) dx = 0;
            if (xx - (x + w - 1 - r) > dx) dx = xx - (x + w - 1 - r);
            int dy = y + r - yy;
            if (dy < 0) dy = 0;
            if (yy - (y + h - 1 - r) > dy) dy = yy - (y + h - 1 - r);
            if (dx * dx + dy * dy <= r * r) {
                fb_px(fb, xx, yy, on);
            }
        }
    }
}

static void fb_circle(fb_t fb, float cx, float cy, float r, bool on, bool fill)
{
    int x0 = (int)floorf(cx - r - 1.5f);
    int x1 = (int)ceilf(cx + r + 1.5f);
    int y0 = (int)floorf(cy - r - 1.5f);
    int y1 = (int)ceilf(cy + r + 1.5f);
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - cx;
            float dy = (float)y - cy;
            float d = sqrtf(dx * dx + dy * dy);
            if (fill ? (d <= r) : (fabsf(d - r) <= 0.55f)) {
                fb_px(fb, x, y, on);
            }
        }
    }
}

/* Rounded-cap thick line (used for the seven-segment clock / temperature digits). */
static void fb_capsule(fb_t fb, float x1, float y1, float x2, float y2, float r, bool on)
{
    float minx = fminf(x1, x2) - r - 1.0f;
    float maxx = fmaxf(x1, x2) + r + 1.0f;
    float miny = fminf(y1, y2) - r - 1.0f;
    float maxy = fmaxf(y1, y2) + r + 1.0f;
    float vx = x2 - x1, vy = y2 - y1;
    float l2 = vx * vx + vy * vy;
    for (int y = (int)floorf(miny); y <= (int)ceilf(maxy); y++) {
        for (int x = (int)floorf(minx); x <= (int)ceilf(maxx); x++) {
            float t = 0.0f;
            if (l2 > 0.0f) {
                t = ((float)x - x1) * vx + ((float)y - y1) * vy;
                t /= l2;
                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
            }
            float dx = (float)x - (x1 + t * vx);
            float dy = (float)y - (y1 + t * vy);
            if (sqrtf(dx * dx + dy * dy) <= r) {
                fb_px(fb, x, y, on);
            }
        }
    }
}

/* ------------------------------------------------------------------ text */

static int fb_tw(const char *s, int scale)
{
    int n = (int)strlen(s);
    if (n <= 0) {
        return 0;
    }
    return n * 6 * scale - scale;
}

static void fb_text(fb_t fb, int x, int y, const char *s, int scale, bool on)
{
    int cx = x;
    for (const char *p = s; *p; p++) {
        unsigned ch = (unsigned char)*p;
        if (ch < FONT5X7_FIRST || ch > FONT5X7_LAST) {
            ch = '?';
        }
        const uint8_t *glyph = k_font5x7[ch - FONT5X7_FIRST];
        for (int gy = 0; gy < 7; gy++) {
            for (int gx = 0; gx < 5; gx++) {
                if ((glyph[gy] >> (4 - gx)) & 1) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            fb_px(fb, cx + gx * scale + sx, y + gy * scale + sy, on);
                        }
                    }
                }
            }
        }
        cx += 6 * scale;
    }
}

static void fb_tcenter(fb_t fb, int y, const char *s, int scale, bool on)
{
    fb_text(fb, (UI_W - fb_tw(s, scale)) / 2, y, s, scale, on);
}

static void fb_tright(fb_t fb, int xr, int y, const char *s, int scale, bool on)
{
    fb_text(fb, xr - fb_tw(s, scale), y, s, scale, on);
}

static void fb_pill(fb_t fb, int x, int y, int w, int h, const char *s, int scale)
{
    fb_rrect_fill(fb, x, y, w, h, 2, true);
    fb_text(fb, x + (w - fb_tw(s, scale)) / 2, y + (h - 7 * scale) / 2, s, scale, false);
}

/* ------------------------------------------------------------------ icons & digits */

/* 4 ascending signal bars: width 2, heights 3/5/7/8, baseline y+8. */
static void draw_wifi(fb_t fb, int x, int y, int level, bool connecting, int64_t ms)
{
    static const int hs[4] = {3, 5, 7, 8};
    for (int i = 0; i < 4; i++) {
        bool active = i < level;
        if (connecting) {
            active = ((ms / 350) % 4) >= i;
        }
        int bx = x + i * 3;
        if (active) {
            fb_fill(fb, bx, y + 8 - hs[i], 2, hs[i], true);
        } else {
            fb_px(fb, bx, y + 7, true);
            fb_px(fb, bx + 1, y + 7, true);
        }
    }
}

/* 9x9 house icon; a slash marks "not linked". */
static void draw_home(fb_t fb, int x, int y, bool linked)
{
    fb_px(fb, x + 4, y, true);
    fb_px(fb, x + 3, y + 1, true);
    fb_px(fb, x + 5, y + 1, true);
    for (int i = 0; i < 4; i++) {
        fb_px(fb, x + i, y + 4 - i, true);
        fb_px(fb, x + 8 - i, y + 4 - i, true);
    }
    fb_vline(fb, x + 1, y + 4, y + 8, true);
    fb_vline(fb, x + 7, y + 4, y + 8, true);
    fb_hline(fb, x + 1, x + 7, y + 8, true);
    fb_fill(fb, x + 3, y + 6, 3, 2, true);
    if (!linked) {
        for (int i = 0; i < 9; i++) {
            fb_px(fb, x + i, y + 8 - i, true);
        }
    }
}

/* 2x2 rounded squares = devices list. */
static void draw_dev_icon(fb_t fb, int x, int y)
{
    fb_rrect_fill(fb, x, y, 4, 4, 1, true);
    fb_rrect_fill(fb, x + 5, y, 4, 4, 1, true);
    fb_rrect_fill(fb, x, y + 5, 4, 4, 1, true);
    fb_rrect_fill(fb, x + 5, y + 5, 4, 4, 1, true);
}

static void top_dots(fb_t fb, int active)
{
    int x0 = UI_W / 2 - (PAGE_COUNT * 4) / 2 + 2;
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (i == active) {
            fb_circle(fb, (float)(x0 + i * 4), 4.5f, 1.7f, true, true);
        } else {
            fb_circle(fb, (float)(x0 + i * 4), 4.5f, 1.0f, true, true);
        }
    }
}

static void draw_top_bar(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    fb_text(fb, 2, 1, "TGOS", 1, true);
    fb_pill(fb, 30, 0, 14, 9, "N1", 1);
    draw_home(fb, 101, 0, st->bound);
    int level = 0;
    if (st->wifi_status >= 2) {
        int rssi = st->rssi;
        level = 4;
        if (rssi <= -75) level = 1;
        else if (rssi <= -65) level = 2;
        else if (rssi <= -55) level = 3;
    }
    draw_wifi(fb, 113, 0, level, st->wifi_status < 2, ms);
    fb_hline(fb, 0, UI_W - 1, 9, true);
}

/* Seven-segment digit, 13x21, rounded bars. */
typedef struct {
    const char *segs;
} seg_t;

static const seg_t k_seg[10] = {
    {"abcdef"}, {"bc"}, {"abged"}, {"abgcd"}, {"fgbc"},
    {"afgcd"}, {"afgedc"}, {"abc"}, {"abcdefg"}, {"abfgcd"},
};

static void draw_digit(fb_t fb, int x, int y, char d)
{
    if (d < '0' || d > '9') {
        return;
    }
    const char *segs = k_seg[d - '0'].segs;
    const float xl = (float)x + 1.5f;
    const float xr = (float)x + 11.5f;
    const float yt = (float)y + 2.0f;
    const float ym = (float)y + 10.5f;
    const float yb = (float)y + 19.0f;
    const float r = 1.55f;
    if (strchr(segs, 'a')) fb_capsule(fb, xl + 1.6f, yt, xr - 1.6f, yt, r, true);
    if (strchr(segs, 'g')) fb_capsule(fb, xl + 1.6f, ym, xr - 1.6f, ym, r, true);
    if (strchr(segs, 'd')) fb_capsule(fb, xl + 1.6f, yb, xr - 1.6f, yb, r, true);
    if (strchr(segs, 'f')) fb_capsule(fb, xl, yt + 1.6f, xl, ym - 1.6f, r, true);
    if (strchr(segs, 'b')) fb_capsule(fb, xr, yt + 1.6f, xr, ym - 1.6f, r, true);
    if (strchr(segs, 'e')) fb_capsule(fb, xl, ym + 1.6f, xl, yb - 1.6f, r, true);
    if (strchr(segs, 'c')) fb_capsule(fb, xr, ym + 1.6f, xr, yb - 1.6f, r, true);
}

static void draw_big_time(fb_t fb, const char *hh, const char *mm, int y, bool colon)
{
    const int x = 32;
    draw_digit(fb, x, y, hh[0]);
    draw_digit(fb, x + 15, y, hh[1]);
    if (colon) {
        fb_circle(fb, 63.5f, (float)y + 6.5f, 1.9f, true, true);
        fb_circle(fb, 63.5f, (float)y + 15.5f, 1.9f, true, true);
    }
    draw_digit(fb, x + 36, y, mm[0]);
    draw_digit(fb, x + 51, y, mm[1]);
}

/* Big temperature: seven-segment digits + degree ring + C. */
static void draw_temp(fb_t fb, int y, const char *temp)
{
    const char *t = temp;
    int w = 0;
    for (const char *p = t; *p; p++) {
        if (*p == '-') {
            w += 10 + 2;
        } else if (*p >= '0' && *p <= '9') {
            w += 13 + 2;
        }
    }
    w -= 2;
    if (w < 0) w = 0;
    int total = w + 21;
    int x = (UI_W - total) / 2;
    int xx = x;
    for (const char *p = t; *p; p++) {
        if (*p == '-') {
            fb_capsule(fb, (float)xx + 1.0f, (float)y + 10.5f, (float)xx + 9.0f, (float)y + 10.5f, 1.6f, true);
            xx += 10 + 2;
        } else if (*p >= '0' && *p <= '9') {
            draw_digit(fb, xx, y, *p);
            xx += 13 + 2;
        }
    }
    fb_circle(fb, (float)xx + 4.0f, (float)y + 3.5f, 2.0f, true, false);
    fb_text(fb, xx + 9, y + 6, "C", 2, true);
}

/* ------------------------------------------------------------------ pages */

static void render_boot(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    fb_clear(fb);
    fb_text(fb, 18, 5, "TGOS", 4, true);
    fb_pill(fb, 20, 37, 17, 12, "N1", 1);
    fb_text(fb, 41, 40, "IOT GATEWAY", 1, true);
    fb_rect(fb, 28, 55, 72, 5, true);
    int w = 8 + (int)(58.0f * (ms >= 2000 ? 1.0f : (float)ms / 2000.0f));
    if (st->wifi_status >= 2) {
        w = 58;
    }
    if (w > 58) w = 58;
    fb_fill(fb, 30, 57, w, 1, true);
}

static void render_clock(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    fb_clear(fb);
    draw_top_bar(fb, st, ms);
    time_t now = time(NULL);
    if (now > 1600000000) {
        struct tm tmv;
        localtime_r(&now, &tmv);
        char hh[4], mm[4], date[24];
        snprintf(hh, sizeof(hh), "%02d", tmv.tm_hour);
        snprintf(mm, sizeof(mm), "%02d", tmv.tm_min);
        draw_big_time(fb, hh, mm, 12, ((ms / 500) % 2) == 0);
        static const char *wd[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
        snprintf(date, sizeof(date), "%s %02d/%02d", wd[tmv.tm_wday & 7], tmv.tm_mon + 1, tmv.tm_mday);
        fb_tcenter(fb, 37, date, 1, true);
    } else {
        fb_tcenter(fb, 18, "--:--", 3, true);
        fb_tcenter(fb, 38, "WAITING FOR TIME", 1, true);
    }
    fb_hline(fb, 0, UI_W - 1, 47, true);
    draw_dev_icon(fb, 2, 51);
    char dev[16];
    snprintf(dev, sizeof(dev), "%d DEV", st->children_count);
    fb_text(fb, 14, 51, dev, 1, true);
    if (st->bound) {
        fb_tright(fb, 114, 51, "TG HOME", 1, true);
        draw_home(fb, 117, 50, true);
    } else {
        fb_tright(fb, 114, 51, "UNBOUND", 1, true);
        draw_home(fb, 117, 50, false);
    }
    top_dots(fb, PAGE_CLOCK);
}

static void render_weather(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    (void)ms;
    fb_clear(fb);
    fb_text(fb, 2, 2, "WEATHER", 1, true);
    fb_tright(fb, 126, 2, "N1", 1, true);
    fb_hline(fb, 0, UI_W - 1, 10, true);
    if (st->weather_ok) {
        char cond[18], temp[8], hum[16], wind[24];
        snprintf(cond, sizeof(cond), "%.17s", st->weather_cond);
        snprintf(temp, sizeof(temp), "%s", st->weather_temp);
        snprintf(hum, sizeof(hum), "HUM %s", st->weather_hum);
        snprintf(wind, sizeof(wind), "WIND %s", st->weather_wind);
        draw_temp(fb, 13, temp);
        fb_tcenter(fb, 36, cond, 1, true);
        fb_hline(fb, 0, UI_W - 1, 46, true);
        fb_text(fb, 2, 52, hum, 1, true);
        fb_tright(fb, 126, 52, wind, 1, true);
    } else {
        fb_tcenter(fb, 24, "NO WEATHER DATA", 1, true);
        fb_tcenter(fb, 36, "CHECK INTERNET", 1, true);
        fb_hline(fb, 0, UI_W - 1, 46, true);
        fb_tcenter(fb, 52, "WILL RETRY", 1, true);
    }
    top_dots(fb, PAGE_WEATHER);
}

static bool ascii_printable(const char *s)
{
    if (s == NULL || s[0] == 0) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p > 0x7E) {
            return false;
        }
    }
    return true;
}

static void child_label(char *out, size_t n, const n1_ui_state_t *st, int idx)
{
    const n1_ui_child_t *c = &st->children[idx];
    if (ascii_printable(c->name)) {
        snprintf(out, n, "%s", c->name);
        return;
    }
    char k[12] = "DEV";
    if (ascii_printable(c->kind)) {
        size_t j = 0;
        for (; c->kind[j] && j < sizeof(k) - 1; j++) {
            k[j] = (char)toupper((unsigned char)c->kind[j]);
        }
        k[j] = 0;
    }
    snprintf(out, n, "%s #%d", k, idx + 1);
}

static void render_devices(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    (void)ms;
    fb_clear(fb);
    fb_text(fb, 2, 2, "DEVICES", 1, true);
    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%d/%d", st->children_online, st->children_count);
    fb_tright(fb, 126, 2, cnt, 1, true);
    fb_hline(fb, 0, UI_W - 1, 10, true);
    int total = st->children_count;
    if (total <= 0) {
        fb_rrect_fill(fb, 56, 14, 7, 7, 1, true);
        fb_rrect_fill(fb, 66, 14, 7, 7, 1, true);
        fb_rrect_fill(fb, 56, 24, 7, 7, 1, true);
        fb_rrect_fill(fb, 66, 24, 7, 7, 1, true);
        fb_tcenter(fb, 34, "NO DEVICES YET", 1, true);
        fb_tcenter(fb, 45, st->bound ? "ADOPT IN TG HOME" : "PAIR N1 IN TG HOME", 1, true);
    } else {
        int maxrows = total > 4 ? 3 : 4;
        int n = total > maxrows ? maxrows : total;
        const int card_h = 11;
        const int gap = 1;
        int y0 = 13 + (48 - (n * card_h + (n - 1) * gap)) / 2;
        for (int i = 0; i < n; i++) {
            int y = y0 + i * (card_h + gap);
            char label[20];
            fb_rect(fb, 2, y, 124, card_h, true);
            child_label(label, sizeof(label), st, i);
            if (st->children[i].online) {
                fb_circle(fb, 8.0f, (float)y + 5.0f, 2.1f, true, true);
            } else {
                fb_circle(fb, 8.0f, (float)y + 5.0f, 2.0f, true, false);
            }
            fb_text(fb, 15, y + 2, label, 1, true);
            fb_tright(fb, 122, y + 2, st->children[i].online ? "ONLINE" : "OFFLINE", 1, true);
        }
        if (total > maxrows) {
            char more[24];
            snprintf(more, sizeof(more), "+%d MORE", total - maxrows);
            fb_tcenter(fb, 56, more, 1, true);
        }
    }
    top_dots(fb, PAGE_DEVICES);
}

static void render_network(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    (void)ms;
    fb_clear(fb);
    fb_text(fb, 2, 2, "NETWORK", 1, true);
    fb_tright(fb, 126, 2, "N1", 1, true);
    fb_hline(fb, 0, UI_W - 1, 10, true);
    if (st->wifi_status >= 2) {
        char ssid[14];
        snprintf(ssid, sizeof(ssid), "%.12s", st->ssid);
        fb_text(fb, 2, 15, "WIFI", 1, true);
        fb_text(fb, 28, 15, ssid, 1, true);
        fb_text(fb, 2, 26, "IP", 1, true);
        fb_text(fb, 28, 26, st->ip, 1, true);
        char sig[16];
        if (st->rssi != 0) {
            snprintf(sig, sizeof(sig), "%d dBm", st->rssi);
        } else {
            snprintf(sig, sizeof(sig), "--");
        }
        fb_text(fb, 2, 37, "RSSI", 1, true);
        fb_text(fb, 32, 37, sig, 1, true);
        int level = 0;
        if (st->rssi != 0) {
            level = 4;
            if (st->rssi <= -75) level = 1;
            else if (st->rssi <= -65) level = 2;
            else if (st->rssi <= -55) level = 3;
        }
        draw_wifi(fb, 110, 36, level, false, 0);
    } else if (st->wifi_status == 1) {
        fb_tcenter(fb, 24, "WIFI CONNECTING", 1, true);
        fb_circle(fb, 64.0f, 40.0f, 2.0f, true, true);
        fb_circle(fb, 55.0f, 40.0f, 1.5f, true, true);
        fb_circle(fb, 73.0f, 40.0f, 1.5f, true, true);
    } else {
        fb_tcenter(fb, 24, "NO WIFI CONFIG", 1, true);
        fb_tcenter(fb, 36, "WRITE NVS 0x9000", 1, true);
    }
    fb_hline(fb, 0, UI_W - 1, 48, true);
    fb_text(fb, 2, 52, "GATEWAY", 1, true);
    fb_tright(fb, 126, 52, st->bound ? "LINKED" : "UNBOUND", 1, true);
    top_dots(fb, PAGE_NETWORK);
}

static void render_page(fb_t fb, int page, const n1_ui_state_t *st, int64_t ms)
{
    switch (page) {
    case PAGE_WEATHER:
        render_weather(fb, st, ms);
        break;
    case PAGE_DEVICES:
        render_devices(fb, st, ms);
        break;
    case PAGE_NETWORK:
        render_network(fb, st, ms);
        break;
    case PAGE_CLOCK:
    default:
        render_clock(fb, st, ms);
        break;
    }
}

/* ------------------------------------------------------------------ task & transitions */

static void flush_if_changed(const fb_t fb)
{
    if (memcmp(fb, s_fb, FB_BYTES) != 0) {
        memcpy(s_fb, fb, FB_BYTES);
        ssd1306_flush_raw(s_fb);
    }
}

static void slide_frame(fb_t out, const fb_t from, const fb_t to, int offset)
{
    for (int p = 0; p < 8; p++) {
        for (int x = 0; x < UI_W; x++) {
            if (x + offset < UI_W) {
                out[p][x] = from[p][x + offset];
            } else {
                out[p][x] = to[p][x + offset - UI_W];
            }
        }
    }
}

static void transition_to(const n1_ui_state_t *st, int next, int64_t now_ms)
{
    memcpy(s_from, s_fb, FB_BYTES);
    render_page(s_target, next, st, now_ms);
    for (int off = SLIDE_COLS; off <= UI_W; off += SLIDE_COLS) {
        slide_frame(s_slide, s_from, s_target, off);
        ssd1306_flush_raw(s_slide);
        vTaskDelay(pdMS_TO_TICKS(SLIDE_STEP_MS));
    }
    memcpy(s_fb, s_target, FB_BYTES);
}

static int page_duration_ms(int page)
{
    switch (page) {
    case PAGE_WEATHER:
        return WEATHER_MS;
    case PAGE_DEVICES:
        return DEVICES_MS;
    case PAGE_NETWORK:
        return NETWORK_MS;
    case PAGE_CLOCK:
    default:
        return CLOCK_MS;
    }
}

static void n1_ui_task(void *arg)
{
    (void)arg;
    if (!ssd1306_init(s_sda, s_scl, s_addr)) {
        ESP_LOGW(TAG, "no OLED, gateway still running");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "OLED UI ready (boot splash -> clock/weather/devices/network)");

    bool booting = true;
    int page = PAGE_CLOCK;
    int64_t boot_start = esp_timer_get_time() / 1000;
    int64_t page_start = boot_start;

    while (true) {
        n1_ui_state_t st;
        n1_ui_snapshot(&st);
        int64_t now_ms = esp_timer_get_time() / 1000;

        if (booting) {
            if (now_ms - boot_start >= BOOT_MS) {
                transition_to(&st, PAGE_CLOCK, now_ms);
                booting = false;
                page = PAGE_CLOCK;
                page_start = now_ms;
                continue;
            }
            render_boot(s_tmp, &st, now_ms - boot_start);
            flush_if_changed(s_tmp);
            vTaskDelay(pdMS_TO_TICKS(TICK_MS));
            continue;
        }

        if (now_ms - page_start >= page_duration_ms(page)) {
            int next = (page + 1) % PAGE_COUNT;
            transition_to(&st, next, now_ms);
            page = next;
            page_start = now_ms;
            continue;
        }

        render_page(s_tmp, page, &st, now_ms);
        flush_if_changed(s_tmp);
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }
}

void n1_ui_start(int sda_gpio, int scl_gpio, int i2c_addr)
{
    s_sda = sda_gpio;
    s_scl = scl_gpio;
    s_addr = i2c_addr;
    xTaskCreate(n1_ui_task, "n1_ui", 6144, NULL, 2, NULL);
}
