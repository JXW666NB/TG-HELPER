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
#include "tg_font_cn12.h"
#include "tg_font_cn16.h"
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

/* ------------------------------------------------------------------ Chinese text (GB2312 12/16 px) */

/* Binary-search a glyph in the generated GB2312 tables. Returns 2*size bytes or NULL. */
static const uint8_t *cn_lookup(int size, uint32_t cp)
{
    const uint16_t *cps;
    const uint8_t *bits;
    int count;
    if (size == 12) {
        cps = k_cn12_cp;
        bits = &k_cn12_bits[0][0];
        count = TG_CN12_COUNT;
    } else {
        cps = k_cn16_cp;
        bits = &k_cn16_bits[0][0];
        count = TG_CN16_COUNT;
    }
    int lo = 0, hi = count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint16_t v = cps[mid];
        if (v == cp) {
            return bits + (size_t)mid * (size_t)size * 2u;
        }
        if (v < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return NULL;
}

static uint32_t utf8_next(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    if (*p == 0) {
        return 0;
    }
    uint32_t cp;
    int extra;
    if (*p < 0x80) {
        *pp = (const char *)(p + 1);
        return *p;
    } else if ((*p & 0xE0) == 0xC0) {
        cp = *p & 0x1F;
        extra = 1;
    } else if ((*p & 0xF0) == 0xE0) {
        cp = *p & 0x0F;
        extra = 2;
    } else if ((*p & 0xF8) == 0xF0) {
        cp = *p & 0x07;
        extra = 3;
    } else {
        *pp = (const char *)(p + 1);
        return 0xFFFD;
    }
    p++;
    for (int i = 0; i < extra; i++) {
        if ((*p & 0xC0) != 0x80) {
            *pp = (const char *)p;
            return 0xFFFD;
        }
        cp = (cp << 6) | (*p & 0x3F);
        p++;
    }
    *pp = (const char *)p;
    return cp;
}

static bool draw_cn(fb_t fb, int x, int y, uint32_t cp, int size, bool on)
{
    const uint8_t *rows = cn_lookup(size, cp);
    if (rows == NULL) {
        return false;
    }
    for (int r = 0; r < size; r++) {
        uint16_t mask = (uint16_t)(((uint16_t)rows[r * 2] << 8) | rows[r * 2 + 1]);
        for (int c = 0; c < size; c++) {
            /* Glyphs are stored left-aligned in `size` bits: bit (size-1) is the
             * leftmost pixel. 12px rows occupy bits 11..0 (not 15..4), so test
             * the size-relative bit instead of always starting at 0x8000. */
            if (mask & (uint16_t)(1u << (size - 1 - c))) {
                fb_px(fb, x + c, y + r, on);
            }
        }
    }
    return true;
}

/* Width of a mixed UTF-8 string: Chinese glyphs use cn_px, ASCII uses 6px (space 4px). */
static int mixed_w(const char *s, int cn_px)
{
    int w = 0;
    const char *p = s;
    while (p && *p) {
        uint32_t cp = utf8_next(&p);
        if (cp == 0) break;
        if (cp == ' ') {
            w += 4;
        } else if (cp < 0x80) {
            w += 6;
        } else {
            w += cn_lookup(cn_px, cp) ? cn_px : 6;
        }
    }
    return w;
}

/* Draw mixed Chinese/ASCII text; returns drawn width. max_w limits the pixel budget. */
static int mixed_text(fb_t fb, int x, int y, const char *s, int cn_px, bool on, int max_w)
{
    int cx = x;
    int start = x;
    const char *p = s;
    while (p && *p) {
        const char *save = p;
        uint32_t cp = utf8_next(&p);
        if (cp == 0) break;
        int adv = (cp == ' ') ? 4 : (cp < 0x80 ? 6 : cn_px);
        if (cp >= 0x80 && cn_lookup(cn_px, cp) == NULL) {
            adv = 6;
        }
        if (max_w > 0 && (cx - start) + adv > max_w) {
            break;
        }
        if (cp == ' ') {
            cx += 4;
        } else if (cp < 0x80) {
            char one[2] = {(char)cp, 0};
            fb_text(fb, cx, y + (cn_px - 7) / 2, one, 1, on);
            cx += 6;
        } else if (draw_cn(fb, cx, y, cp, cn_px, on)) {
            cx += cn_px;
        } else {
            (void)save;
            fb_text(fb, cx, y + (cn_px - 7) / 2, "?", 1, on);
            cx += 6;
        }
    }
    return cx - start;
}

static void mixed_center(fb_t fb, int y, const char *s, int cn_px, bool on)
{
    mixed_text(fb, (UI_W - mixed_w(s, cn_px)) / 2, y, s, cn_px, on, 0);
}

static void mixed_right(fb_t fb, int xr, int y, const char *s, int cn_px, bool on)
{
    mixed_text(fb, xr - mixed_w(s, cn_px), y, s, cn_px, on, 0);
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

static void top_dots(fb_t fb, int active, float y)
{
    int x0 = UI_W / 2 - (PAGE_COUNT * 4) / 2 + 2;
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (i == active) {
            fb_circle(fb, (float)(x0 + i * 4), y, 1.7f, true, true);
        } else {
            fb_circle(fb, (float)(x0 + i * 4), y, 1.0f, true, true);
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

static const char *cond_zh(const char *en)
{
    if (en == NULL || en[0] == 0) {
        return "";
    }
    if (strstr(en, "THUNDER")) return "雷阵雨";
    if (strstr(en, "SNOW")) {
        if (strstr(en, "HEAVY")) return "大雪";
        if (strstr(en, "LIGHT") || strstr(en, "PATCHY")) return "小雪";
        return "雪";
    }
    if (strstr(en, "SLEET") || strstr(en, "ICE")) return "雨夹雪";
    if (strstr(en, "HEAVY RAIN") || strstr(en, "TORRENTIAL")) return "大雨";
    if (strstr(en, "MODERATE RAIN")) return "中雨";
    if (strstr(en, "LIGHT RAIN") || strstr(en, "DRIZZLE")) return "小雨";
    if (strstr(en, "RAIN") || strstr(en, "SHOWER")) return "阵雨";
    if (strstr(en, "FOG") || strstr(en, "MIST")) return "雾";
    if (strstr(en, "OVERCAST")) return "阴";
    if (strstr(en, "CLOUDY")) return "多云";
    if (strstr(en, "SUNNY") || strstr(en, "CLEAR")) return "晴";
    if (strstr(en, "HAZE") || strstr(en, "SMOKE")) return "霾";
    if (strstr(en, "WIND")) return "大风";
    return "";
}

static void page_header(fb_t fb, const char *title, const char *right, int active)
{
    mixed_text(fb, 2, 0, title, 16, true, 124);
    if (right && right[0]) {
        fb_tright(fb, 126, 4, right, 1, true);
    }
    top_dots(fb, active, 7.5f);
    fb_hline(fb, 0, UI_W - 1, 16, true);
}

static void render_boot(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    fb_clear(fb);
    fb_text(fb, 18, 4, "TGOS", 4, true);
    fb_pill(fb, 21, 38, 17, 12, "N1", 1);
    mixed_text(fb, 42, 36, "智能网关", 16, true, 84);
    fb_rect(fb, 28, 56, 72, 5, true);
    int w = 8 + (int)(58.0f * (ms >= 2000 ? 1.0f : (float)ms / 2000.0f));
    if (st->wifi_status >= 2) {
        w = 58;
    }
    if (w > 58) w = 58;
    fb_fill(fb, 30, 58, w, 1, true);
}

static void render_clock(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    fb_clear(fb);
    draw_top_bar(fb, st, ms);
    time_t now = time(NULL);
    if (now > 1600000000) {
        struct tm tmv;
        localtime_r(&now, &tmv);
        char hh[4], mm[4], date[16];
        snprintf(hh, sizeof(hh), "%02d", tmv.tm_hour);
        snprintf(mm, sizeof(mm), "%02d", tmv.tm_min);
        draw_big_time(fb, hh, mm, 12, ((ms / 500) % 2) == 0);
        static const char *wd[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
        snprintf(date, sizeof(date), "%02d/%02d", tmv.tm_mon + 1, tmv.tm_mday);
        int total = 32 + 4 + fb_tw(date, 1);
        int x = (UI_W - total) / 2;
        mixed_text(fb, x, 34, wd[tmv.tm_wday & 7], 16, true, 32);
        fb_text(fb, x + 32 + 4, 38, date, 1, true);
    } else {
        fb_tcenter(fb, 12, "--:--", 3, true);
        mixed_center(fb, 35, "等待对时", 12, true);
    }
    fb_hline(fb, 0, UI_W - 1, 50, true);
    draw_dev_icon(fb, 2, 52);
    char dev[24];
    snprintf(dev, sizeof(dev), "%d 台设备", st->children_count);
    mixed_text(fb, 14, 51, dev, 12, true, 60);
    if (st->bound) {
        mixed_right(fb, 114, 51, "已连接", 12, true);
        draw_home(fb, 117, 52, true);
    } else {
        mixed_right(fb, 114, 51, "未绑定", 12, true);
        draw_home(fb, 117, 52, false);
    }
    top_dots(fb, PAGE_CLOCK, 4.5f);
}

static bool temp_valid(const char *t)
{
    if (t == NULL) {
        return false;
    }
    for (const char *p = t; *p; p++) {
        if ((*p >= '0' && *p <= '9') || *p == '-') {
            return true;
        }
    }
    return false;
}

static void render_weather(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    (void)ms;
    fb_clear(fb);
    page_header(fb, "天气", "N1", PAGE_WEATHER);
    if (st->weather_ok) {
        char temp[8], zh_cond[12], cond[18], hum[24], wind[28];
        snprintf(temp, sizeof(temp), "%s", st->weather_temp);
        snprintf(cond, sizeof(cond), "%.17s", st->weather_cond);
        snprintf(zh_cond, sizeof(zh_cond), "%s", cond_zh(cond));
        snprintf(hum, sizeof(hum), "湿度 %s", st->weather_hum);
        snprintf(wind, sizeof(wind), "风速 %s", st->weather_wind);
        if (temp_valid(temp)) {
            draw_temp(fb, 17, temp);
        } else {
            fb_tcenter(fb, 19, "N/A", 3, true);
        }
        if (zh_cond[0]) {
            mixed_center(fb, 39, zh_cond, 12, true);
        } else {
            fb_tcenter(fb, 42, cond, 1, true);
        }
        mixed_text(fb, 2, 52, hum, 12, true, 60);
        mixed_right(fb, 126, 52, wind, 12, true);
    } else {
        mixed_center(fb, 27, "暂无天气", 16, true);
        mixed_center(fb, 48, "联网后自动获取", 12, true);
    }
    top_dots(fb, PAGE_WEATHER, 7.5f);
}

static void child_label(char *out, size_t n, const n1_ui_state_t *st, int idx)
{
    const n1_ui_child_t *c = &st->children[idx];
    if (c->name[0]) {
        snprintf(out, n, "%s", c->name);
        return;
    }
    char k[12] = "DEV";
    if (c->kind[0]) {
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
    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%d 台", st->children_count);
    page_header(fb, "设备", cnt, PAGE_DEVICES);
    int total = st->children_count;
    if (total <= 0) {
        fb_rrect_fill(fb, 56, 14, 7, 7, 1, true);
        fb_rrect_fill(fb, 66, 14, 7, 7, 1, true);
        fb_rrect_fill(fb, 56, 24, 7, 7, 1, true);
        fb_rrect_fill(fb, 66, 24, 7, 7, 1, true);
        mixed_center(fb, 33, "暂无设备", 16, true);
        mixed_center(fb, 50, st->bound ? "在 TG Home 中添加" : "请先配对 N1", 12, true);
    } else {
        int n = total > 3 ? 3 : total;
        int y0 = 20 + (3 - n) * 7;
        for (int i = 0; i < n; i++) {
            int y = y0 + i * 14;
            char label[64];
            fb_rect(fb, 2, y, 124, 13, true);
            child_label(label, sizeof(label), st, i);
            if (st->children[i].generic) {
                /* 通用 JSON 设备：不探测在线，用实心方块 + 协议名区分 */
                fb_rrect_fill(fb, 6, y + 4, 5, 5, 1, true);
            } else if (st->children[i].online) {
                fb_circle(fb, 8.0f, (float)y + 6.5f, 2.1f, true, true);
            } else {
                fb_circle(fb, 8.0f, (float)y + 6.5f, 2.0f, true, false);
            }
            mixed_text(fb, 15, y + 1, label, 12, true, 78);
            const char *status = st->children[i].online ? "在线" : "离线";
            if (st->children[i].generic) {
                if (strcmp(st->children[i].proto, "serial") == 0) {
                    status = "串口";
                } else if (strcmp(st->children[i].proto, "udp") == 0) {
                    status = "UDP";
                } else if (strcmp(st->children[i].proto, "tcp") == 0) {
                    status = "TCP";
                } else if (strcmp(st->children[i].proto, "mqtt") == 0) {
                    status = "MQTT";
                } else {
                    status = "N1";
                }
            }
            mixed_right(fb, 122, y + 1, status, 12, true);
        }
    }
    top_dots(fb, PAGE_DEVICES, 7.5f);
}

static void render_network(fb_t fb, const n1_ui_state_t *st, int64_t ms)
{
    (void)ms;
    fb_clear(fb);
    page_header(fb, "网络", "N1", PAGE_NETWORK);
    if (st->wifi_status >= 2) {
        char ssid[14];
        snprintf(ssid, sizeof(ssid), "%.12s", st->ssid);
        fb_text(fb, 2, 21, "WiFi", 1, true);
        fb_text(fb, 32, 21, ssid, 1, true);
        fb_text(fb, 2, 32, "IP", 1, true);
        fb_text(fb, 24, 32, st->ip, 1, true);
        mixed_text(fb, 2, 40, "信号", 12, true, 30);
        char sig[16];
        if (st->rssi != 0) {
            snprintf(sig, sizeof(sig), "%d dBm", st->rssi);
        } else {
            snprintf(sig, sizeof(sig), "--");
        }
        fb_text(fb, 32, 42, sig, 1, true);
        int level = 0;
        if (st->rssi != 0) {
            level = 4;
            if (st->rssi <= -75) level = 1;
            else if (st->rssi <= -65) level = 2;
            else if (st->rssi <= -55) level = 3;
        }
        draw_wifi(fb, 110, 40, level, false, 0);
    } else if (st->wifi_status == 1) {
        mixed_center(fb, 27, "正在连接 WiFi", 12, true);
        fb_circle(fb, 64.0f, 46.0f, 2.0f, true, true);
        fb_circle(fb, 55.0f, 46.0f, 1.5f, true, true);
        fb_circle(fb, 73.0f, 46.0f, 1.5f, true, true);
    } else {
        mixed_center(fb, 27, "未配置 WiFi", 12, true);
        mixed_center(fb, 42, "请写入 NVS 0x9000", 12, true);
    }
    mixed_text(fb, 2, 52, "网关", 12, true, 30);
    mixed_right(fb, 126, 52, st->bound ? "已连接" : "未绑定", 12, true);
    top_dots(fb, PAGE_NETWORK, 7.5f);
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

/* OLED I2C pin candidates for the small Super Mini boards (ordered by preference).
 * Classic ESP32 keeps the fixed SDA=21 / SCL=22 wiring from n1_main.c. */
static const int k_oled_pairs[][2] = {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    {8, 9}, {5, 6}, {6, 7}, {4, 5}, {3, 4}, {2, 3}, {1, 2}, {0, 1}, {10, 9}, {10, 8}, {20, 21},
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
    {8, 9}, {5, 6}, {6, 7}, {4, 5}, {3, 4}, {2, 3}, {1, 2}, {0, 1}, {10, 9}, {11, 12},
    {13, 14}, {15, 16}, {17, 18}, {21, 18},
#else
    {21, 22},
#endif
};

static void n1_ui_task(void *arg)
{
    (void)arg;
    bool oled_ok;
    int used_sda = s_sda;
    int used_scl = s_scl;
    if (s_sda < 0 || s_scl < 0) {
        int pair_count = (int)(sizeof(k_oled_pairs) / sizeof(k_oled_pairs[0]));
        oled_ok = ssd1306_init_auto(k_oled_pairs, pair_count, s_addr, &used_sda, &used_scl);
        if (oled_ok) {
            ESP_LOGI(TAG, "OLED auto-detected on SDA=%d SCL=%d", used_sda, used_scl);
        }
    } else {
        oled_ok = ssd1306_init(s_sda, s_scl, s_addr);
    }
    if (!oled_ok) {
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
