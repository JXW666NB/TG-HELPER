/*
 * tg_l2_ui - the lamp's own system UI: boot animation then the home screen.
 *
 * The glasses shell (tg_shell.c) is one large C UI that also owns pages, apps and the assistant; the lamp only
 * needs the first two screens, so this file carries the same visual language in a small package:
 *
 *   - splash: the liquid colour field (two crossing waves + three drifting blobs, read through the boot palette)
 *     with the letters of "TGOS" fading in one by one - the algorithm is the one verified on the glasses.
 *   - home: the same field as a wallpaper, a large clock, the date and the network state.
 *
 * Everything is integer maths and draws through the tg_disp_* API, so the panel geometry comes from tg_board.h.
 *
 * Part of TGOS (MicroPython usermod) for the ESP32-S3 lamp.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"

#include "tg_display/tg_display.h"
#include "tg_display/tg_font5x7.h"
#include "tg_board.h"
#include "tg_lan/tg_lan.h"
#include "tg_l2_ui.h"
#include "tg_l2_music.h"

static const char *TAG = "tg_l2_ui";

#define SPLASH_MS        2600
#define SPLASH_FADE_IN   700
#define SPLASH_LETTER    400

static int16_t s_sin[256];
static uint16_t s_pal[256];
static bool s_tables_ready;

static int64_t s_boot_us;
static volatile int s_ai_state;   /* 0 idle, 1 listening, 2 thinking, 3 speaking */
static volatile bool s_ai_page;   /* assistant page visible */
static volatile int64_t s_ai_hold_until_us;
static char s_ai_lines[4][84];    /* 最近 4 行对话 */
static int s_ai_line_count;
static volatile int s_ai_level;
static bool s_splash_done;

/* ------------------------------------------------------------------ helpers */

static uint16_t lerp565(uint16_t a, uint16_t b, int t, int tmax)
{
    if (tmax <= 0) {
        return b;
    }
    if (t < 0) {
        t = 0;
    } else if (t > tmax) {
        t = tmax;
    }
    const int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
    const int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
    const int r = ar + ((br - ar) * t) / tmax;
    const int g = ag + ((bg - ag) * t) / tmax;
    const int bl = ab + ((bb - ab) * t) / tmax;
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

static void tables_build(void)
{
    for (int i = 0; i < 256; i++) {
        s_sin[i] = (int16_t)(sinf((float)i * 6.2831853f / 256.0f) * 1023.0f);
    }
    static const uint16_t stops[6] = {
        0xF9F1, 0xD9B6, 0x9C1E, 0x3ABE, 0x9C1E, 0xD9B6,
    };
    const int seg = 256 / 5;
    for (int i = 0; i < 256; i++) {
        const int a = i / seg;
        const int b = (a + 1 < 6) ? a + 1 : 5;
        s_pal[i] = lerp565(stops[a], stops[b], i % seg, seg);
    }
    s_tables_ready = true;
}

/* ------------------------------------------------------------- splash frame */

/* The field: bottom carries the colour, top dissolves, two crossing waves make the liquid look. */
static void draw_field(int64_t t_ms, int brightness_scale, int drift_speed_x, int drift_speed_y)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }
    const int drift_x = (int)((t_ms * drift_speed_x) / 1000);
    const int drift_y = (int)((t_ms * drift_speed_y) / 1000);
    const int spin = (int)(t_ms / 12);
    const int fade_from = TG_H * 55 / 100;

    int bx[3], by[3];
    for (int b = 0; b < 3; b++) {
        bx[b] = (TG_W * (b + 1)) / 4 - drift_x - b * 9;
        by[b] = (TG_H * (b + 1)) / 4 - drift_y + ((b & 1) ? 6 : -6);
    }
    const int blob_r = 32;
    const int blob_r2 = blob_r * blob_r;

    for (int y = 0; y < TG_H; y++) {
        const int row = y * TG_W;
        int shape;
        if (y >= fade_from) {
            shape = 255;
        } else {
            const int q = (y * 255) / fade_from;
            shape = (q * q) / 255;
        }
        const int v = y + drift_y;
        for (int x = 0; x < TG_W; x++) {
            const int u = x + drift_x;
            const int a1 = s_sin[((u * 2 + v * 3) >> 2) & 255];
            const int a2 = s_sin[((u * 3 - v * 2 + spin) >> 2) & 255];
            const int w = (a1 + a2) >> 1;
            const int phase = ((w >> 3) + spin) & 255;

            int lift = 0;
            for (int b = 0; b < 3; b++) {
                const int ddx = x - bx[b];
                const int ddy = y - by[b];
                if (ddx < -256 || ddx > 256 || ddy < -256 || ddy > 256) {
                    continue;
                }
                const int d2 = ddx * ddx + ddy * ddy;
                if (d2 < blob_r2) {
                    lift += (70 * (blob_r2 - d2)) / blob_r2;
                }
            }
            int bright = ((shape + lift) * brightness_scale) / 1000;
            if (bright > 255) {
                bright = 255;
            }
            fb[row + x] = lerp565(0x0000, s_pal[phase], bright, 255);
        }
    }
    tg_disp_dirty(0, 0, TG_W, TG_H);
}

static void draw_splash(int64_t t_ms)
{
    uint16_t *fb = (uint16_t *)tg_disp_fb();
    if (fb == NULL) {
        return;
    }
    int ramp = (int)((t_ms * 1000) / SPLASH_FADE_IN);
    if (ramp > 1000) {
        ramp = 1000;
    }
    draw_field(t_ms, ramp, 70, 45);

    /* "TGOS", one letter at a time; the wordmark is 4 glyphs wide. */
    static const char k_word[5] = "TGOS";
    static const int k_letter_start[4] = {180, 300, 420, 540};
    const int scale = 4;
    const int glyph_w = 5 * scale;
    const int glyph_h = 7 * scale;
    const int gap = scale;
    const int total_w = 4 * glyph_w + 3 * gap;
    int tx = (TG_W - total_w) / 2;
    const int ty = (TG_H - glyph_h) / 2 - 4;

    for (int i = 0; i < 4; i++) {
        const int lt = (int)(t_ms - k_letter_start[i]);
        if (lt <= 0) {
            continue;
        }
        int a = (lt * 255) / SPLASH_LETTER;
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
                    const int ry = ty + gy * scale + sy;
                    if (ry < 0 || ry >= TG_H - 2) {
                        continue;
                    }
                    for (int sx = 0; sx < scale; sx++) {
                        const int rx = tx + gx * scale + sx;
                        if (rx < 0 || rx >= TG_W - 1) {
                            continue;
                        }
                        const int sidx = (ry + 2) * TG_W + (rx + 1);
                        fb[sidx] = lerp565(fb[sidx], 0x0000, (a * 110) / 255, 255);
                        const int idx = ry * TG_W + rx;
                        fb[idx] = lerp565(fb[idx], 0xFFFF, a, 255);
                    }
                }
            }
        }
        tx += glyph_w + gap;
    }
    tg_disp_dirty(0, 0, TG_W, TG_H);
}

/* ---------------------------------------------------------------- home page */


/* Wi-Fi icon: three arcs and a dot, the shape phones use. state 2 = connected (white + green dot),
 * 1 = connecting (amber), 0 = not configured / offline (dark grey arcs with a red slash). */
static void wifi_icon(int x, int y, int state)
{
    const uint16_t col = (state >= 2) ? 0xFFFF : (state == 1 ? 0xFFE0 : 0x7BEF);
    const int cx = x + 7;
    const int cy = y + 10;
    /* arcs: upper half circles of radius 4, 7, 10 pixels */
    static const int radii[3] = {4, 7, 10};
    for (int k = 0; k < 3; k++) {
        const int r = radii[k];
        for (int dx = -r; dx <= 0; dx++) {
            const int d2 = r * r - dx * dx;
            int dy = 0;
            while ((dy + 1) * (dy + 1) <= d2) {
                dy++;
            }
            tg_disp_fill(cx + dx, cy - dy, 1, 1, col);
            tg_disp_fill(cx - dx, cy - dy, 1, 1, col);
        }
    }
    /* the dot at the bottom of the fan */
    tg_disp_fill(cx - 1, cy + 1, 3, 3, (state >= 2) ? 0x07E0 : col);
    if (state == 0) {
        /* slash: a clear "no network" reading, not just a colour change */
        for (int i = 0; i < 16; i++) {
            tg_disp_fill(x + i, y + 15 - i, 2, 2, 0xF800);
        }
    }
}

static void draw_home(int64_t t_ms)
{
    /* Wallpaper: the same field, half as bright so white text stays readable. */
    draw_field(t_ms, 520, 18, 12);

    const time_t now = time(NULL);
    const bool time_valid = now > 1600000000;
    char hm[24];
    char date[32];
    if (time_valid) {
        struct tm tm_local;
        localtime_r(&now, &tm_local);
        snprintf(hm, sizeof(hm), "%02d:%02d", tm_local.tm_hour, tm_local.tm_min);
        snprintf(date, sizeof(date), "%04d/%02d/%02d",
                 tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday);
    } else {
        snprintf(hm, sizeof(hm), "--:--");
        snprintf(date, sizeof(date), "----/--/--");
    }

    /* Top-left: date, with the network state right next to it. */
    tg_disp_text(4, 3, date, time_valid ? 0xE71C : 0x8410, -1, 1);
    wifi_icon(4 + tg_disp_text_width(date, 1) + 6, 0, tg_lan_status());

    /* Clock: scale 4 keeps "12:34" inside 160 px. */
    const int cw = tg_disp_text_width(hm, 4);
    tg_disp_text((TG_W - cw) / 2, TG_H / 2 - 26, hm, time_valid ? 0xFFFF : 0x8410, -1, 4);

    /* Music strip: shown while a song is playing / paused / being searched. */
    char mtitle[96] = "";
    char martist[48] = "";
    char msource[16] = "";
    int mstate = 0;
    tg_l2_music_status(mtitle, sizeof(mtitle), martist, sizeof(martist), &mstate);
    tg_l2_music_source(msource, sizeof(msource));
    if (mstate == TG_MUSIC_PLAYING || mstate == TG_MUSIC_PAUSED || mstate == TG_MUSIC_SEARCHING) {
        const char *st = (mstate == TG_MUSIC_PLAYING) ? "播放中" :
                         (mstate == TG_MUSIC_PAUSED) ? "已暂停" : "搜索中";
        tg_disp_fill(0, 102, TG_W, 19, 0x0000);
        const int sw = tg_disp_text_width(st, 1);
        const int sx = TG_W - sw - 4;
        tg_disp_text(sx, 105, st, (mstate == TG_MUSIC_PAUSED) ? 0xFD20 : 0x07FF, -1, 1);
        char line[160];
        const char *s_short = (strcmp(msource, "kuwo") == 0) ? "酷我" :
                              (strcmp(msource, "kugou") == 0) ? "酷狗" :
                              (strcmp(msource, "netease") == 0) ? "网易" : "";
        if (martist[0]) {
            if (s_short[0]) {
                snprintf(line, sizeof(line), "音乐[%s] %s - %s", s_short, mtitle, martist);
            } else {
                snprintf(line, sizeof(line), "音乐 %s - %s", mtitle, martist);
            }
        } else {
            if (s_short[0]) {
                snprintf(line, sizeof(line), "音乐[%s] %s", s_short, mtitle);
            } else {
                snprintf(line, sizeof(line), "音乐 %s", mtitle);
            }
        }
        /* truncate to the space left of the state label (UTF-8 aware) */
        const int maxw = sx - 8;
        char fit[160];
        size_t out = 0;
        const unsigned char *p = (const unsigned char *)line;
        while (*p && out + 1 < sizeof(fit) - 3) {
            size_t clen = 1;
            if ((*p & 0xE0) == 0xC0) clen = 2;
            else if ((*p & 0xF0) == 0xE0) clen = 3;
            else if ((*p & 0xF8) == 0xF0) clen = 4;
            memcpy(fit + out, p, clen);
            fit[out + clen] = 0;
            if (tg_disp_text_width(fit, 1) > maxw) {
                fit[out] = 0;
                break;
            }
            out += clen;
            p += clen;
        }
        if (*p && out + 2 < sizeof(fit)) {
            fit[out++] = '.';
            fit[out++] = '.';
            fit[out] = 0;
        }
        tg_disp_text(4, 105, fit, 0xFFFF, -1, 1);
    }

    /* Gesture bar, like the glasses home screen. */
    tg_disp_fill((TG_W - 44) / 2, TG_H - 5, 44, 2, 0xFFFF);
    tg_disp_dirty(0, 0, TG_W, TG_H);
}


/* -------------------------------------------------------------------- task */

static void draw_ai_screen(int64_t t_ms);
static void draw_ai_page_glasses(int64_t t_ms);

static void ui_task(void *arg)
{
    ESP_LOGI("tg_l2", "ui: task start");
    (void)arg;
    if (!s_tables_ready) {
        tables_build();
    }
    int64_t last_frame = 0;
    while (true) {
        const int64_t t = (esp_timer_get_time() - s_boot_us) / 1000;
        if (!s_splash_done) {
            draw_splash(t);
            tg_disp_flush();
            if (t > SPLASH_MS) {
                s_splash_done = true;
                ESP_LOGI(TAG, "splash done, home");
            }
            vTaskDelay(pdMS_TO_TICKS(33));
            continue;
        }
        /* 助手对话页优先：录音/思考/回答期间以及结束后一段时间都停留在这一页。 */
        if (s_ai_page || esp_timer_get_time() < s_ai_hold_until_us) {
            if (esp_timer_get_time() >= s_ai_hold_until_us && s_ai_state == 0) {
                s_ai_page = false;
            }
            draw_ai_page_glasses(t);
            tg_disp_flush();
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }
        /* Home redraws twice a second (clock + music state/countdown-free strip). */
        if (t - last_frame >= 500) {
            last_frame = t;
            draw_home(t);
            tg_disp_flush();
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}



/* ================= 助手对话页（照搬眼镜 tg_shell 的页面逻辑，适配 160x128） =================
 *
 * 眼镜的助手页由三部分组成：顶部 11px 应用栏（左 TG HELPER、右状态）、液晶光球（聆听时居中、
 * 出字后缩成顶栏小徽标）、以及 12px 字的对话窗口（气泡区别人说话，自动缓慢滚到底）。
 * 这里把同样的布局搬到台灯的 160x128：栏高 12、行高 13、可见 8 行。
 */

#define AI_LINE_H      13
#define AI_TEXT_TOP    20
#define AI_LINE_PX     (TG_W - 8)
#define AI_TEXT_LINES  64
#define AI_LINE_CHARS  48
#define AI_VIEW_LINES  ((TG_H - AI_TEXT_TOP) / AI_LINE_H)

static char s_txt[AI_TEXT_LINES][AI_LINE_CHARS + 1];
static int s_txt_lines;
static float s_scroll_y;
static float s_scroll_target;
static float s_orb_r = 14.0f;
static float s_orb_r_target = 14.0f;
static int64_t s_orbs_t = 0;
static int64_t s_manual_until_us;
static int64_t s_orb_enter_us;
static int s_countdown = -1;
static float s_level_smooth;      /* 平滑后的音量，避免光球抖动 */      /* >=0 时底部显示录音倒计时 */      /* 光球入场动画起点 */   /* 手动滚动后暂停自动跟随 */

/* 颜色随页面淡入淡出（黑->目标） */
static uint16_t fade_colour(uint16_t c, float k)
{
    if (k >= 0.999f) {
        return c;
    }
    const int r = (int)(((c >> 11) & 0x1F) * k);
    const int g = (int)(((c >> 5) & 0x3F) * k);
    const int b = (int)((c & 0x1F) * k);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* 液晶光球：四个瓣绕中心漂移，每瓣画三层同心圆，越靠中心越亮。 */
static void fill_disc(int cx, int cy, int r, uint16_t color)
{
    if (r <= 0) {
        return;
    }
    const int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        const int y = cy + dy;
        if (y < 0 || y >= TG_H) {
            continue;
        }
        const int w = (int)sqrtf((float)(r2 - dy * dy));
        tg_disp_fill(cx - w, y, 2 * w + 1, 1, color);
    }
}

static void draw_orb(int cx, int cy, int base_r, int level)
{
    static const uint16_t core[3] = { 0x04B0, 0x07FF, 0xBFFF };   /* 暗青 / 青 / 近白 */
    const int t = (int)((esp_timer_get_time() / 3000) & 0xFFFF);
    const int breathe = base_r * (12 + (level * 18) / 100) / 40;
    const int r0 = base_r + breathe;

    for (int i = 0; i < 4; i++) {
        const float a = (float)t * 0.012f + (float)i * 1.5708f;
        const int wob = (int)(sinf((float)(t + i * 40) * 0.03f) * r0 * 0.18f);
        const int bx = cx + (int)(cosf(a) * (float)r0 * 0.55f);
        const int by = cy + (int)(sinf(a) * (float)r0 * 0.42f);
        int br = r0 * 72 / 100 + wob;
        if (br < 3) {
            br = 3;
        }
        for (int k = 2; k >= 0; k--) {
            fill_disc(bx, by, br * (46 + k * 27) / 100, core[k]);
        }
    }
    fill_disc(cx, cy, base_r / 3 + 1, 0xFFFF);
}

/* 顶部应用栏：左 TGAI，右状态；对话出现后小光球缩在状态左侧，不会压住标题。 */
static void draw_ai_header(const char *status, float k, bool show_orb, int level)
{
    tg_disp_fill(0, 0, TG_W, 12, fade_colour(0x1082, k));
    tg_disp_fill(0, 12, TG_W, 1, fade_colour(0x2104, k));
    tg_disp_text(4, 1, "TGAI", fade_colour(0x07FF, k), -1, 1);
    int right = TG_W - 4;
    if (show_orb) {
        right -= 12;                       /* 给光球徽标留位置 */
        draw_orb(TG_W - 8, 6, 4, level);
    }
    if (status != NULL && status[0] != 0) {
        const int w = tg_disp_text_width(status, 1);
        tg_disp_text(right - w, 1, status, fade_colour(0x8410, k), -1, 1);
    }
}

/* UTF-8 逐字按像素宽度折行：ASCII 6px、汉字 12px。 */
static void ai_wrap(const char *text, int first_line_chars)
{
    (void)first_line_chars;
    int line = s_txt_lines;
    int px = 0;
    int n = 0;
    const unsigned char *p = (const unsigned char *)text;
    if (line >= AI_TEXT_LINES) {
        return;
    }
    s_txt[line][0] = 0;
    while (*p != 0) {
        int len = 1;
        if ((*p & 0xE0) == 0xC0) {
            len = 2;
        } else if ((*p & 0xF0) == 0xE0) {
            len = 3;
        } else if ((*p & 0xF8) == 0xF0) {
            len = 4;
        }
        if (len == 1 && p[0] == '\n') {
            /* 换行符直接断行，不占像素 */
            s_txt[line][n] = 0;
            line++;
            n = 0;
            px = 0;
            if (line >= AI_TEXT_LINES) {
                break;
            }
            s_txt[line][0] = 0;
            p += 1;
            continue;
        }
        const int w = (len == 1) ? 6 : 12;
        if (px + w > AI_LINE_PX || n + len >= AI_LINE_CHARS) {
            s_txt[line][n] = 0;
            line++;
            n = 0;
            px = 0;
            if (line >= AI_TEXT_LINES) {
                break;
            }
            s_txt[line][0] = 0;
        }
        for (int i = 0; i < len && p[i] != 0; i++) {
            s_txt[line][n++] = (char)p[i];
        }
        px += w;
        p += len;
    }
    if (line < AI_TEXT_LINES && n > 0) {
        s_txt[line][n] = 0;
        line++;
    }
    s_txt_lines = line;
}

/* 说话人前缀决定气泡底色：用户偏暖、TGAI 深灰、工具结果绿/红。 */
static uint16_t bubble_colour(const char *line)
{
    if (strncmp(line, "你：", 7) == 0) {
        return 0x3A49;
    }
    if (strncmp(line, "[工具成功", 10) == 0) {
        return 0x0320;
    }
    if (strncmp(line, "[工具失败", 10) == 0) {
        return 0x3000;
    }
    return 0x2104;
}

static const char *bubble_body(const char *line)
{
    if (strncmp(line, "你：", 7) == 0) {
        return line + 7;
    }
    if (strncmp(line, "TGAI：", 10) == 0) {
        return line + 10;
    }
    if (strncmp(line, "[工具", 7) == 0) {
        return line;
    }
    return line;
}

static void draw_bubble(int y, const char *line)
{
    const bool mine = (strncmp(line, "你：", 7) == 0);
    const char *body = bubble_body(line);
    const int tw = tg_disp_text_width(body, 1);
    int w = tw + 6;
    if (w > TG_W - 8) {
        w = TG_W - 8;
    }
    const int bh = AI_LINE_H - 3;
    const int bx = mine ? (TG_W - w - 3) : 3;
    const int tx = bx + 3;
    tg_disp_fill(bx, y - 1, w, bh, bubble_colour(line));
    tg_disp_text(tx, y, body, 0xFFFF, -1, 1);
}

static void draw_ai_page_glasses(int64_t t_ms)
{
    static const char *k_status[4] = { "待命", "聆听中…", "思考中…", "说话中…" };
    static int64_t s_page_t0;
    static int s_page_state = -1;
    const int st = (s_ai_state >= 1 && s_ai_state <= 3) ? s_ai_state : 0;
    /* 电平平滑：快速上升、缓慢回落，看起来像在"呼吸"而不是抖。 */
    {
        const float target = (float)s_ai_level;
        const float k_up = 0.55f, k_dn = 0.12f;
        s_level_smooth += (target - s_level_smooth) * (target > s_level_smooth ? k_up : k_dn);
    }
    const int level = (int)s_level_smooth;
    if (st != s_page_state) {
        s_page_state = st;
        s_page_t0 = t_ms;
    }
    /* 页面淡入 0..260ms */
    const float k = (t_ms - s_page_t0 < 260) ? (float)(t_ms - s_page_t0) / 260.0f : 1.0f;

    tg_disp_fill(0, 0, TG_W, TG_H, fade_colour(0x0841, k));
    draw_ai_header(k_status[st], k, s_txt_lines > 0 && s_countdown < 0, level);

    const float r_target = (s_txt_lines == 0) ? (13.0f + level * 0.16f) : 9.0f;
    s_orb_r += (r_target - s_orb_r) * 0.25f;
    float enter = 1.0f;
    const int64_t now_us = esp_timer_get_time();
    const float et = (float)(now_us - s_orb_enter_us) / 380000.0f;
    if (et < 1.0f) {
        const float u = et - 1.0f;
        const float c1 = 1.70158f;
        enter = 1.0f + (c1 + 1.0f) * u * u * u + c1 * u * u;
        if (enter < 0.0f) {
            enter = 0.0f;
        }
    }

    /* 对话窗口：自动滚到底，滚动带动画 */
    const float total_h = (float)(s_txt_lines * AI_LINE_H);
    const float view_h = (float)(AI_VIEW_LINES * AI_LINE_H);
    float max_scroll = total_h - view_h;
    if (max_scroll < 0) {
        max_scroll = 0;
    }
    if (esp_timer_get_time() >= s_manual_until_us) {
        s_scroll_target = max_scroll;          /* 自动跟随最新一行 */
    }
    if (s_scroll_target > max_scroll) {
        s_scroll_target = max_scroll;
    }
    if (s_scroll_target < 0) {
        s_scroll_target = 0;
    }
    const float diff = s_scroll_target - s_scroll_y;
    if (diff > 0.5f) {
        s_scroll_y += diff * 0.3f;
    } else if (diff < -0.5f) {
        s_scroll_y += diff * 0.3f;
    } else {
        s_scroll_y = s_scroll_target;
    }
    if (s_scroll_y < 0) {
        s_scroll_y = 0;
    }
    if (s_scroll_y > max_scroll) {
        s_scroll_y = max_scroll;
    }

    const int first = (int)(s_scroll_y / AI_LINE_H);
    const int off = (int)s_scroll_y % AI_LINE_H;
    for (int i = 0; i <= AI_VIEW_LINES; i++) {
        const int idx = first + i;
        if (idx >= s_txt_lines || s_txt[idx][0] == 0) {
            continue;
        }
        const int y = AI_TEXT_TOP + i * AI_LINE_H - off;
        if (y < AI_TEXT_TOP - AI_LINE_H || y + AI_LINE_H > TG_H) {
            continue;
        }
        draw_bubble(y, s_txt[idx]);
    }

    /* ---- 光球层：画在对话文字之上 ----
     * 录音中：底部中心弹出小光球，随音量跳动，并在下方显示 -N- 倒计时；
     * 待机（没有对话时）：光球居中欢迎；有对话时缩进顶栏徽标。 */
    if (s_countdown >= 0) {
        const int cy = TG_H - 30;
        const int cx = TG_W / 2;
        const int rr = 7 + level / 12;
        /* 外圈随音量扩张的细环 */
        for (int a = 0; a < 360; a += 6) {
            const float rad = (float)a * 3.14159265f / 180.0f;
            const int x = cx + (int)(cosf(rad) * (rr + 4));
            const int y = cy + (int)(sinf(rad) * (rr + 4));
            if (x >= 0 && x < TG_W - 1 && y >= 0 && y < TG_H - 1) {
                tg_disp_fill(x, y, 2, 2, level > 55 ? 0x07FF : 0x0480);
            }
        }
        draw_orb(cx, cy, rr, level);
        char line[16];
        snprintf(line, sizeof(line), "-%d-", s_countdown);
        const int w = tg_disp_text_width(line, 1);
        tg_disp_text((TG_W - w) / 2, TG_H - 13, line, 0x07FF, -1, 1);
    } else if (s_txt_lines == 0) {
        draw_orb(TG_W / 2, TG_H / 2 + 6, (int)(s_orb_r * enter), level);
        const char *hint = "长按说话 · 短按退出";
        const int w = tg_disp_text_width(hint, 1);
        tg_disp_text((TG_W - w) / 2, TG_H - 13, hint, 0x8410, -1, 1);
    }
}

void tg_l2_ui_ai_page(int on)
{
    if (on) {
        /* 不清空对话：从主页再次进入助手时接着上一段聊。 */
        s_orb_enter_us = esp_timer_get_time();
        s_ai_page = true;
        s_ai_hold_until_us = esp_timer_get_time() + 60000000;
    } else {
        s_ai_page = false;        /* 短按退出：立即回主页 */
        s_countdown = -1;
    }
}

/* 显示层过滤 Markdown 标记，避免屏幕上出现 ** 这类字符。 */
static void ui_strip_md(char *s)
{
    char *w = s;
    for (char *r = s; *r != 0; r++) {
        if (*r == '*' || *r == '#' || *r == '`' || *r == '~') {
            continue;
        }
        *w++ = *r;
    }
    *w = 0;
}

void tg_l2_ui_ai_line(const char *who, const char *text)
{
    if (text == NULL || text[0] == 0) {
        return;
    }
    /* 消息可能比一行长很多：按整段长度分配，绝不能在这里截断（截断会切坏 UTF-8，
     * 显示成两个问号）。折行全部交给 ai_wrap。 */
    const size_t need = strlen(text) + 16;
    char *msg = (char *)malloc(need);
    if (msg == NULL) {
        return;
    }
    const bool user = (who != NULL && who[0] == 'u');
    if (who != NULL && who[0] == 't') {
        snprintf(msg, need, "[工具%s", text);
    } else {
        snprintf(msg, need, "%s%s", user ? "你：" : "TGAI：", text);
    }
    ui_strip_md(msg);
    s_ai_page = true;
    ai_wrap(msg, 0);
    free(msg);
    s_ai_hold_until_us = esp_timer_get_time() + 30000000;
}

/* 助手页是否在前台：编码器据此把旋转交给滚动，而不是调灯头角度。 */
bool tg_l2_ui_ai_visible(void)
{
    return s_ai_page && (s_ai_state != 0 || esp_timer_get_time() < s_ai_hold_until_us);
}

/* 编码器一格 = 滚动一行；用户手动滚动后 5 秒内不自动跟随。 */
void tg_l2_ui_ai_scroll(int detents)
{
    if (detents == 0) {
        return;
    }
    s_manual_until_us = esp_timer_get_time() + 5000000;
    s_scroll_target += (float)detents * AI_LINE_H;
    const float total_h = (float)(s_txt_lines * AI_LINE_H);
    const float view_h = (float)(AI_VIEW_LINES * AI_LINE_H);
    const float max_scroll = total_h > view_h ? total_h - view_h : 0;
    if (s_scroll_target < 0) {
        s_scroll_target = 0;
    }
    if (s_scroll_target > max_scroll) {
        s_scroll_target = max_scroll;
    }
    s_ai_hold_until_us = esp_timer_get_time() + 30000000;   /* 有操作就不退出 */
}

/* 任何操作都延长助手页停留时间（30 秒无操作才退出）。 */
void tg_l2_ui_ai_touch(void)
{
    s_ai_hold_until_us = esp_timer_get_time() + 30000000;
}

/* 用户主动退出：立刻回主页，不要等"结束后保留"的计时。 */
void tg_l2_ui_ai_exit(void)
{
    s_ai_page = false;
    s_ai_hold_until_us = 0;
    s_countdown = -1;
}

void tg_l2_ui_ai_countdown(int sec)
{
    s_countdown = sec;
    if (sec >= 0) {
        s_ai_page = true;
        s_ai_hold_until_us = esp_timer_get_time() + 60000000;
    }
}

void tg_l2_ui_ai_state(int state, int level)
{
    s_ai_state = state;
    if (level >= 0) {
        s_ai_level = level;
    }
}

/* 唤醒界面：同眼镜的光球风格（多层圆环随音量脉动）+ 状态文字 */
static void draw_ai_screen(int64_t t_ms)
{
    tg_disp_fill(0, 0, TG_W, TG_H, 0x0000);
    const int cx = TG_W / 2;
    const int cy = TG_H / 2 - 6;
    const int base = 12 + (s_ai_level * 26) / 100;
    const int breathe = (int)((sinf((float)t_ms * 0.006f) + 1.0f) * 3.0f);
    static const uint16_t cols[3] = {0x04B0, 0x07FF, 0xFFFF};
    for (int k = 0; k < 3; k++) {
        const int r = base + breathe + k * 6;
        for (int a = 0; a < 360; a += 3) {
            const float rad = (float)a * 3.14159265f / 180.0f;
            const int x = cx + (int)(cosf(rad) * r);
            const int y = cy + (int)(sinf(rad) * r);
            if (x >= 0 && x < TG_W && y >= 0 && y < TG_H) {
                tg_disp_fill(x, y, 2, 2, cols[k]);
            }
        }
    }
    tg_disp_fill(cx - base / 2, cy - base / 2, base, base, 0xFFFF);
    static const char *k_txt[4] = {"", "聆听中...", "思考中...", "说话中..."};
    const int st = s_ai_state >= 1 && s_ai_state <= 3 ? s_ai_state : 0;
    const int w = tg_disp_text_width(k_txt[st], 1);
    tg_disp_text((TG_W - w) / 2, TG_H - 14, k_txt[st], 0xE71C, -1, 1);
    tg_disp_dirty(0, 0, TG_W, TG_H);
}

void tg_l2_ui_start(void)
{
    s_boot_us = esp_timer_get_time();
    ESP_LOGI("tg_l2", "ui: heap free=%u internal=%u psram=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    TaskHandle_t h = NULL;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(ui_task, "tg_l2_ui", 6144, NULL, 5, &h, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ESP_LOGW("tg_l2", "ui: psram task failed, retry internal");
        ok = xTaskCreate(ui_task, "tg_l2_ui", 6144, NULL, 5, &h);
    }
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "ui task create failed");
    }
}
