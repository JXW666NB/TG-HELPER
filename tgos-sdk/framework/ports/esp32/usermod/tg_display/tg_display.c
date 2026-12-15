/*
 * tg_display - ST7735S portrait-panel driver with a shadow framebuffer.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * Design:
 *   - All drawing writes into a 160x80 RGB565 shadow framebuffer in PSRAM.
 *   - flush() pushes only the dirty rectangle over SPI, so callers can draw
 *     many primitives and pay the SPI cost once per frame.
 *   - screenshot() returns an RLE-compressed snapshot of the framebuffer,
 *     which is what lets the host (PC) "see" the panel while debugging.
 *
 * Panel wiring (verified on the TG glasses V3 board):
 *   SCL=GPIO20  SDA=GPIO21  CS=GPIO22  DC=GPIO23
 *   Backlight is active-low and tied to GND on this board.
 *   The 0.96" ST7735S panel is 132x162 GRAM used as 160x80 landscape,
 *   with a (1, 26) offset and MADCTL=0x20 (MV only).
 */

#include "tg_devmgr/tg_devmgr.h"
#include <string.h>

#include "py/runtime.h"
#include "../tg_mem/tg_mem.h"
#include "py/obj.h"
#include "py/mphal.h"
#include "py/stream.h"

#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "tg_display.h"
#include "tg_font5x7.h"
#include "tg_cn_font.h"



/* defined below: only the display owner may draw while no app owns the screen */
static bool caller_may_draw(void);

/* Geometry, pins and panel tuning all live in the board header (tg_board/tg_board.h). */
#include "tg_board.h"

/* ST7735 command set (subset) */
#define ST_SWRESET 0x01
#define ST_SLPOUT 0x11
#define ST_INVOFF 0x20
#define ST_INVON 0x21
#define ST_DISPON 0x29
#define ST_CASET 0x2A
#define ST_RASET 0x2B
#define ST_RAMWR 0x2C
#define ST_MADCTL 0x36
#define ST_COLMOD 0x3A

static const char *TAG = "tg_display";

static spi_device_handle_t s_spi;
static uint16_t *s_fb;
static uint8_t *s_row_buf; /* big-endian pixel bytes for one row */
/* The panel is a device the console can see. It is always on - nothing shuts the screen down - but having it in
 * the registry is what lets /ctl answer "who owns the display" the same way it answers it for the microphone. */
static const tg_dev_desc_t s_panel_desc = {
    .name = "panel",
    .priority = 2,
    .always_on = true,
    .ops = { .up = NULL, .down = NULL },
};
static bool s_ready;

/* dirty rectangle; empty when x1 < x0 */
static int s_dx0, s_dy0, s_dx1, s_dy1;

/* ---------------------------------------------------------------- helpers */

static inline void dirty_add(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > TG_W) {
        w = TG_W - x;
    }
    if (y + h > TG_H) {
        h = TG_H - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    if (s_dx1 < s_dx0) {
        s_dx0 = x;
        s_dy0 = y;
        s_dx1 = x + w;
        s_dy1 = y + h;
        return;
    }
    if (x < s_dx0) {
        s_dx0 = x;
    }
    if (y < s_dy0) {
        s_dy0 = y;
    }
    if (x + w > s_dx1) {
        s_dx1 = x + w;
    }
    if (y + h > s_dy1) {
        s_dy1 = y + h;
    }
}

static inline void dirty_clear(void)
{
    s_dx0 = TG_W;
    s_dy0 = TG_H;
    s_dx1 = -1;
    s_dy1 = -1;
}

/* ------------------------------------------------------------- panel side */

static esp_err_t lcd_write(const uint8_t *data, size_t len, bool is_cmd)
{
    if (len == 0) {
        return ESP_OK;
    }
    gpio_set_level((gpio_num_t)TG_PIN_DC, is_cmd ? 0 : 1);
    spi_transaction_t t = {0};
    t.length = len * 8;
    t.tx_buffer = data;
    return spi_device_polling_transmit(s_spi, &t);
}

static esp_err_t lcd_cmd(uint8_t cmd)
{
    return lcd_write(&cmd, 1, true);
}

static esp_err_t lcd_data(const uint8_t *data, size_t len)
{
    return lcd_write(data, len, false);
}

static esp_err_t lcd_cmd_data(uint8_t cmd, const uint8_t *data, size_t len)
{
    esp_err_t err = lcd_cmd(cmd);
    if (err == ESP_OK && len > 0) {
        err = lcd_data(data, len);
    }
    return err;
}

static void lcd_set_window(int x, int y, int w, int h)
{
    const uint16_t x0 = (uint16_t)(x + TG_X_OFFSET);
    const uint16_t x1 = (uint16_t)(x + w - 1 + TG_X_OFFSET);
    const uint16_t y0 = (uint16_t)(y + TG_Y_OFFSET);
    const uint16_t y1 = (uint16_t)(y + h - 1 + TG_Y_OFFSET);
    const uint8_t caset[4] = {x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF};
    const uint8_t raset[4] = {y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF};
    lcd_cmd_data(ST_CASET, caset, 4);
    lcd_cmd_data(ST_RASET, raset, 4);
    lcd_cmd(ST_RAMWR);
}

/* ------------------------------------------------------------- public API */

static void tg_display_open(void)
{
    if (s_ready) {
        return;
    }

    /* framebuffer: prefer PSRAM (internal RAM is scarce on P4) */
    if (s_fb == NULL) {
        s_fb = (uint16_t *)heap_caps_malloc(TG_W * TG_H * sizeof(uint16_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_fb == NULL) {
            s_fb = (uint16_t *)heap_caps_malloc(TG_W * TG_H * sizeof(uint16_t),
                                                MALLOC_CAP_8BIT);
        }
        if (s_fb == NULL) {
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("tg_display: no memory for framebuffer"));
        }
        memset(s_fb, 0, TG_W * TG_H * sizeof(uint16_t));
    }

    /* The panel expects each RGB565 pixel MSB first. A uint16_t buffer would be
     * sent low byte first on this little-endian core, so pixels are re-packed
     * into this scratch row. */
    if (s_row_buf == NULL) {
        /* DMA-capable and internal, deliberately.
         *
         * The row buffer used to come from the ordinary allocator (PSRAM), so every SPI transaction needed a
         * private bounce buffer inside internal DMA memory. After the wake engine loads its model and the
         * audio path comes up, that memory is gone and the log filled with "setup_dma_priv_buffer: Failed to
         * allocate priv TX buffer" - hundreds of lines per boot, and on some boots the panel stopped updating
         * altogether. One 320-byte buffer reserved here removes the per-transaction allocation entirely. */
        s_row_buf = (uint8_t *)tg_mem_alloc("disp.row", TG_W * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (s_row_buf == NULL) {
            s_row_buf = (uint8_t *)m_malloc(TG_W * 2);
        }
        if (s_row_buf == NULL) {
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("tg_display: no memory for row buffer"));
        }
    }

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << TG_PIN_DC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level((gpio_num_t)TG_PIN_DC, 1);

    spi_bus_config_t bus = {
        .mosi_io_num = TG_PIN_SDA,
        .miso_io_num = -1,
        .sclk_io_num = TG_PIN_SCL,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = TG_W * TG_H * sizeof(uint16_t) + 8,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t dev = {
        .clock_speed_hz = TG_SPI_HZ,
        .mode = 0,
        .spics_io_num = TG_PIN_CS,
        .queue_size = 4,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &s_spi));

    /* Hardware reset when the board wires one (the lamp does, the glasses do not). */
#if TG_PIN_RST >= 0
    {
        const gpio_config_t rst = {
            .pin_bit_mask = (1ULL << TG_PIN_RST),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&rst);
        gpio_set_level((gpio_num_t)TG_PIN_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level((gpio_num_t)TG_PIN_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level((gpio_num_t)TG_PIN_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(120));
    }
#endif

    /* init sequence (matches the firmware driver that was verified on hardware) */
    lcd_cmd(ST_SWRESET);
    vTaskDelay(pdMS_TO_TICKS(150));
    lcd_cmd(ST_SLPOUT);
    vTaskDelay(pdMS_TO_TICKS(120));

    const uint8_t frmctr1[3] = {0x05, 0x3C, 0x3C};
    const uint8_t frmctr2[3] = {0x05, 0x3C, 0x3C};
    const uint8_t frmctr3[6] = {0x05, 0x3C, 0x3C, 0x05, 0x3C, 0x3C};
    const uint8_t invctr = 0x00;
    const uint8_t pwctr1[3] = {0x28, 0x08, 0x04};
    const uint8_t pwctr2 = 0xC0;
    const uint8_t pwctr3[2] = {0x0D, 0x00};
    const uint8_t pwctr4[2] = {0x8D, 0x2A};
    const uint8_t pwctr5[2] = {0x8D, 0xEE};
    const uint8_t vmctr1 = 0x1A;
    const uint8_t madctl = TG_MADCTL;
    const uint8_t colmod = 0x05; /* 16 bit/pixel */
    const uint8_t gmctrp1[16] = {0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
                                 0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10};
    const uint8_t gmctrn1[16] = {0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
                                 0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10};

    lcd_cmd_data(0xB1, frmctr1, 3);
    lcd_cmd_data(0xB2, frmctr2, 3);
    lcd_cmd_data(0xB3, frmctr3, 6);
    lcd_cmd_data(0xB4, &invctr, 1); /* vendor register: ignored by this panel */
#if TG_INVERT
    lcd_cmd(ST_INVON);              /* glasses panel: without this black looks white */
#else
    lcd_cmd(ST_INVOFF);             /* lamp panel: normal polarity */
#endif
    lcd_cmd_data(0xC0, pwctr1, 3);
    lcd_cmd_data(0xC1, &pwctr2, 1);
    lcd_cmd_data(0xC2, pwctr3, 2);
    lcd_cmd_data(0xC3, pwctr4, 2);
    lcd_cmd_data(0xC4, pwctr5, 2);
    lcd_cmd_data(0xC5, &vmctr1, 1);
    lcd_cmd_data(ST_MADCTL, &madctl, 1);
    lcd_cmd_data(ST_COLMOD, &colmod, 1);
    lcd_cmd_data(0xE0, gmctrp1, 16);
    lcd_cmd_data(0xE1, gmctrn1, 16);
    lcd_cmd(ST_DISPON);
    vTaskDelay(pdMS_TO_TICKS(100));

    /* Backlight: the lamp panel has a BLK pin and it must be driven, otherwise the panel looks dead even though
     * every command arrived. Boards without the pin (the glasses) define TG_PIN_BL as -1. */
#if TG_PIN_BL >= 0
    {
        const gpio_config_t bl = {
            .pin_bit_mask = (1ULL << TG_PIN_BL),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&bl);
        gpio_set_level((gpio_num_t)TG_PIN_BL, 1);
        ESP_LOGI(TAG, "backlight on (GPIO%d)", TG_PIN_BL);
    }
#endif

    tg_dev_register(&s_panel_desc);
    s_ready = true;
    dirty_clear();
    ESP_LOGI(TAG, "display ready: %dx%d, SPI 40 MHz, MADCTL=0x%02X", TG_W, TG_H, TG_MADCTL);
}


/* --- dimming for the always-on screen ------------------------------------
 *
 * The backlight is not controlled by a pin on this board, so "dim" has to be done in the pixels: every value that
 * leaves for the panel is scaled, with an 8-bit shift so the operation is cheap on 12,800 pixels per frame.
 * 100 = unchanged, 25 = a quarter brightness (what the idle screen uses).
 */
static volatile int s_dim_pct = 100;

void tg_display_set_dim(int pct)
{
    if (pct < 5) {
        pct = 5;
    }
    if (pct > 100) {
        pct = 100;
    }
    s_dim_pct = pct;
}

int tg_display_get_dim(void)
{
    return s_dim_pct;
}

/* Scale one RGB565 line in place when dimming is active. */
void tg_display_dim_line(uint16_t *px, size_t n)
{
    const int pct = s_dim_pct;
    if (pct >= 100 || px == NULL) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        const uint16_t v = px[i];
        const int r = ((v >> 11) & 0x1F) * pct / 100;
        const int g = ((v >> 5) & 0x3F) * pct / 100;
        const int b = (v & 0x1F) * pct / 100;
        px[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}

static void tg_display_flush_internal(void)
{
    if (!caller_may_draw()) {
        return;
    }
    if (!s_ready || s_dx1 <= s_dx0 || s_dy1 <= s_dy0) {
        dirty_clear();
        return;
    }
    const int x = s_dx0, y = s_dy0;
    const int w = s_dx1 - s_dx0, h = s_dy1 - s_dy0;
    dirty_clear();

    lcd_set_window(x, y, w, h);

    /* send row by row: repack each pixel as MSB-first bytes */
    gpio_set_level((gpio_num_t)TG_PIN_DC, 1);
    const int dim = s_dim_pct;
    for (int row = 0; row < h; row++) {
        const uint16_t *src = s_fb + (size_t)(y + row) * TG_W + x;
        for (int col = 0; col < w; col++) {
            uint16_t px = src[col];
            if (dim < 100) {
                /* Dimming happens here, at the only place pixels leave for the panel: the idle screen is the same
                 * drawing, just darker, so nothing else in the system has to know about it. */
                const int r = ((px >> 11) & 0x1F) * dim / 100;
                const int g = ((px >> 5) & 0x3F) * dim / 100;
                const int b = (px & 0x1F) * dim / 100;
                px = (uint16_t)((r << 11) | (g << 5) | b);
            }
            s_row_buf[col * 2] = (uint8_t)(px >> 8);
            s_row_buf[col * 2 + 1] = (uint8_t)(px & 0xFF);
        }
        spi_transaction_t t = {0};
        t.length = (size_t)w * 16;
        t.tx_buffer = s_row_buf;
        spi_device_polling_transmit(s_spi, &t);
    }
}

/* ------------------------------------------------------------ primitives */

static void fill_rect_raw(int x, int y, int w, int h, uint16_t color)
{
    if (!caller_may_draw()) {
        return;
    }
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > TG_W) {
        w = TG_W - x;
    }
    if (y + h > TG_H) {
        h = TG_H - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int row = 0; row < h; row++) {
        uint16_t *dst = s_fb + (size_t)(y + row) * TG_W + x;
        for (int col = 0; col < w; col++) {
            dst[col] = color;
        }
    }
    dirty_add(x, y, w, h);
}

static void draw_char_raw(int x, int y, char ch, uint16_t fg, uint16_t bg, int scale, bool use_bg)
{
    if (ch < FONT5X7_FIRST || ch > FONT5X7_LAST) {
        ch = '?';
    }
    const uint8_t *glyph = k_font5x7[(int)ch - FONT5X7_FIRST];
    for (int row = 0; row < 7; row++) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 5; col++) {
            const bool on = (bits >> (4 - col)) & 1;
            if (!on && !use_bg) {
                continue;
            }
            const uint16_t color = on ? fg : bg;
            if (scale == 1) {
                const int px = x + col, py = y + row;
                if (px >= 0 && px < TG_W && py >= 0 && py < TG_H) {
                    s_fb[(size_t)py * TG_W + px] = color;
                }
            } else {
                fill_rect_raw(x + col * scale, y + row * scale, scale, scale, color);
            }
        }
    }
    dirty_add(x, y, 5 * scale, 7 * scale);
}

/* ------------------------------------------------------------ CJK support */

/* k_cn_codes is sorted ascending, so a binary search is enough. */
static const uint8_t *cn_lookup(uint32_t cp)
{
    if (cp < k_cn_codes[0] || cp > k_cn_codes[CN_FONT_N - 1]) {
        return NULL;
    }
    int lo = 0, hi = CN_FONT_N - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const uint16_t v = k_cn_codes[mid];
        if (v == cp) {
            return k_cn_bits[mid];
        }
        if (v < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return NULL;
}

/* 12x12 glyph; each row is 2 bytes, bit15 = leftmost pixel */
static void draw_cn_raw(int x, int y, const uint8_t *glyph, uint16_t fg, uint16_t bg,
                        int scale, bool use_bg)
{
    for (int row = 0; row < CN_FONT_H; row++) {
        const uint16_t word = (uint16_t)((glyph[row * 2] << 8) | glyph[row * 2 + 1]);
        for (int col = 0; col < CN_FONT_W; col++) {
            const bool on = (word >> (15 - col)) & 1;
            if (!on && !use_bg) {
                continue;
            }
            const uint16_t color = on ? fg : bg;
            if (scale == 1) {
                const int px = x + col, py = y + row;
                if (px >= 0 && px < TG_W && py >= 0 && py < TG_H) {
                    s_fb[(size_t)py * TG_W + px] = color;
                }
            } else {
                fill_rect_raw(x + col * scale, y + row * scale, scale, scale, color);
            }
        }
    }
    dirty_add(x, y, CN_FONT_W * scale, CN_FONT_H * scale);
}

/* Missing glyph: outline box */
static void draw_missing_raw(int x, int y, uint16_t fg, int scale)
{
    const int w = CN_FONT_W * scale, h = CN_FONT_H * scale;
    fill_rect_raw(x, y, w, scale, fg);
    fill_rect_raw(x, y + h - scale, w, scale, fg);
    fill_rect_raw(x, y, scale, h, fg);
    fill_rect_raw(x + w - scale, y, scale, h, fg);
}

/* Decode one UTF-8 codepoint; returns bytes consumed (>=1) */
static int utf8_next(const uint8_t **pp, uint32_t *cp)
{
    const uint8_t *p = *pp;
    const uint8_t c = *p;
    int len;
    uint32_t v;
    if (c < 0x80) {
        v = c;
        len = 1;
    } else if ((c & 0xE0) == 0xC0) {
        v = c & 0x1F;
        len = 2;
    } else if ((c & 0xF0) == 0xE0) {
        v = c & 0x0F;
        len = 3;
    } else if ((c & 0xF8) == 0xF0) {
        v = c & 0x07;
        len = 4;
    } else {
        *pp = p + 1;
        *cp = '?';
        return 1;
    }
    for (int k = 1; k < len; k++) {
        if ((p[k] & 0xC0) != 0x80) {
            *pp = p + 1;
            *cp = '?';
            return 1;
        }
        v = (v << 6) | (p[k] & 0x3F);
    }
    *pp = p + len;
    *cp = v;
    return len;
}

/* Draw a UTF-8 string: ASCII uses the 5x7 font, everything else the 12x12
 * glyph table. ASCII is vertically centred against the taller CJK cell.
 * Returns the x advance in pixels. */
static int draw_text_raw(int x, int y, const char *s, uint16_t fg, uint16_t bg,
                         int scale, bool use_bg)
{
    const int sc = scale < 1 ? 1 : scale;
    int cx = x;
    const uint8_t *p = (const uint8_t *)s;

    while (*p) {
        uint32_t cp;
        utf8_next(&p, &cp);

        if (cp == '\n') {
            continue;
        }

        if (cp < 0x80) {
            /* ASCII: 6 px advance, 7 px tall, centred in the 12 px cell */
            if (use_bg) {
                fill_rect_raw(cx, y + 2 * sc, 5 * sc, 7 * sc, bg);
            }
            draw_char_raw(cx, y + 2 * sc, (char)cp, fg, bg, sc, use_bg);
            cx += 6 * sc;
        } else {
            const uint8_t *g = cn_lookup(cp);
            if (g != NULL) {
                draw_cn_raw(cx, y, g, fg, bg, sc, use_bg);
            } else {
                draw_missing_raw(cx, y, fg, sc);
            }
            cx += (CN_FONT_W + 1) * sc;
        }
    }
    return cx - x;
}

/* Text width in pixels for the same rules as draw_text_raw() */
static int text_width_raw(const char *s, int scale)
{
    const int sc = scale < 1 ? 1 : scale;
    int w = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp;
        utf8_next(&p, &cp);
        if (cp == '\n') {
            continue;
        }
        w += (cp < 0x80) ? 6 * sc : (CN_FONT_W + 1) * sc;
    }
    return w;
}

/* ------------------------------------------------------- python bindings */

static mp_obj_t py_init(void)
{
    tg_display_open();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_init_obj, py_init);

static mp_obj_t py_clear(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    uint16_t color = n_args >= 1 ? (uint16_t)mp_obj_get_int(args[0]) : 0;
    fill_rect_raw(0, 0, TG_W, TG_H, color);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_clear_obj, 0, 1, py_clear);


/* blit_mono(x, y, w, h, data, fg, bg): a 1-bit-per-pixel bitmap, rows padded to whole bytes,
 * MSB first. This is what video and any other frame data needs: doing it pixel by pixel from
 * Python costs more time than the frame interval itself. */
static mp_obj_t py_blit_mono(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    (void)n_args;
    const int x = mp_obj_get_int(args[0]);
    const int y = mp_obj_get_int(args[1]);
    const int w = mp_obj_get_int(args[2]);
    const int h = mp_obj_get_int(args[3]);
    size_t len = 0;
    const uint8_t *bits = (const uint8_t *)mp_obj_str_get_data(args[4], &len);
    const uint16_t fg = (uint16_t)mp_obj_get_int(args[5]);
    const uint16_t bg = (n_args >= 7) ? (uint16_t)mp_obj_get_int(args[6]) : 0;
    if (w <= 0 || h <= 0 || w > TG_W || h > TG_H) {
        return mp_const_none;
    }
    const size_t stride = (size_t)((w + 7) / 8);
    if (len < stride * (size_t)h) {
        mp_raise_ValueError(MP_ERROR_TEXT("bitmap is shorter than w*h/8"));
    }
    if (!caller_may_draw()) {
        return mp_const_none;
    }
    const int x0 = (x < 0) ? 0 : x;
    const int y0 = (y < 0) ? 0 : y;
    const int x1 = (x + w > TG_W) ? TG_W : x + w;
    const int y1 = (y + h > TG_H) ? TG_H : y + h;
    for (int row = y0; row < y1; row++) {
        const uint8_t *src = bits + (size_t)(row - y) * stride;
        uint16_t *dst = s_fb + (size_t)row * TG_W;
        for (int col = x0; col < x1; col++) {
            const int bit = (col - x);
            const uint8_t byte = src[bit >> 3];
            const bool on = (byte >> (7 - (bit & 7))) & 1;
            dst[col] = on ? fg : bg;
        }
    }
    dirty_add(x0, y0, x1 - x0, y1 - y0);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_blit_mono_obj, 6, 7, py_blit_mono);

static mp_obj_t py_fill_rect(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    (void)n_args;
    int x = mp_obj_get_int(args[0]);
    int y = mp_obj_get_int(args[1]);
    int w = mp_obj_get_int(args[2]);
    int h = mp_obj_get_int(args[3]);
    uint16_t color = (uint16_t)mp_obj_get_int(args[4]);
    fill_rect_raw(x, y, w, h, color);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_fill_rect_obj, 5, 5, py_fill_rect);

static mp_obj_t py_pixel(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    (void)n_args;
    int x = mp_obj_get_int(args[0]);
    int y = mp_obj_get_int(args[1]);
    uint16_t color = (uint16_t)mp_obj_get_int(args[2]);
    if (x >= 0 && x < TG_W && y >= 0 && y < TG_H) {
        s_fb[(size_t)y * TG_W + x] = color;
        dirty_add(x, y, 1, 1);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_pixel_obj, 3, 3, py_pixel);

static mp_obj_t py_hline(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    (void)n_args;
    fill_rect_raw(mp_obj_get_int(args[0]), mp_obj_get_int(args[1]),
                  mp_obj_get_int(args[2]), 1, (uint16_t)mp_obj_get_int(args[3]));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_hline_obj, 4, 4, py_hline);

static mp_obj_t py_vline(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    (void)n_args;
    fill_rect_raw(mp_obj_get_int(args[0]), mp_obj_get_int(args[1]),
                  1, mp_obj_get_int(args[2]), (uint16_t)mp_obj_get_int(args[3]));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_vline_obj, 4, 4, py_vline);

static mp_obj_t py_rect(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    (void)n_args;
    const int x = mp_obj_get_int(args[0]);
    const int y = mp_obj_get_int(args[1]);
    const int w = mp_obj_get_int(args[2]);
    const int h = mp_obj_get_int(args[3]);
    const uint16_t color = (uint16_t)mp_obj_get_int(args[4]);
    fill_rect_raw(x, y, w, 1, color);
    fill_rect_raw(x, y + h - 1, w, 1, color);
    fill_rect_raw(x, y, 1, h, color);
    fill_rect_raw(x + w - 1, y, 1, h, color);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_rect_obj, 5, 5, py_rect);

/* text(x, y, s, fg, scale=1, bg=-1) -- ASCII + CJK, UTF-8 aware */
static mp_obj_t py_text(size_t n_args, const mp_obj_t *args)
{
    tg_display_open();
    const int x = mp_obj_get_int(args[0]);
    const int y = mp_obj_get_int(args[1]);
    const char *s = mp_obj_str_get_str(args[2]);
    const uint16_t fg = (uint16_t)mp_obj_get_int(args[3]);
    const int scale = n_args >= 5 ? mp_obj_get_int(args[4]) : 1;
    const int bg_i = n_args >= 6 ? mp_obj_get_int(args[5]) : -1;
    const bool use_bg = bg_i >= 0;
    const uint16_t bg = use_bg ? (uint16_t)bg_i : 0;
    draw_text_raw(x, y, s, fg, bg, scale, use_bg);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_text_obj, 4, 6, py_text);

/* text_width(s, scale=1) -> pixels */
static mp_obj_t py_text_width(size_t n_args, const mp_obj_t *args)
{
    const char *s = mp_obj_str_get_str(args[0]);
    const int scale = n_args >= 2 ? mp_obj_get_int(args[1]) : 1;
    return mp_obj_new_int(text_width_raw(s, scale));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_text_width_obj, 1, 2, py_text_width);

static mp_obj_t py_flush(void)
{
    tg_display_flush_internal();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_flush_obj, py_flush);

/* screenshot() -> bytes, RLE: "TGR1" w:u16 h:u16 then (count:u8 pixel:u16le)* */
static mp_obj_t py_screenshot(void)
{
    tg_display_open();

    /* worst case: every pixel differs -> 3 bytes per pixel + header */
    const size_t cap = 8 + (size_t)TG_W * TG_H * 3;
    uint8_t *out = (uint8_t *)m_malloc(cap);
    size_t n = 0;
    out[n++] = 'T';
    out[n++] = 'G';
    out[n++] = 'R';
    out[n++] = '1';
    out[n++] = TG_W & 0xFF;
    out[n++] = (TG_W >> 8) & 0xFF;
    out[n++] = TG_H & 0xFF;
    out[n++] = (TG_H >> 8) & 0xFF;

    const size_t total = (size_t)TG_W * TG_H;
    size_t i = 0;
    while (i < total) {
        const uint16_t px = s_fb[i];
        size_t run = 1;
        while (i + run < total && s_fb[i + run] == px && run < 255) {
            run++;
        }
        out[n++] = (uint8_t)run;
        out[n++] = px & 0xFF;
        out[n++] = (px >> 8) & 0xFF;
        i += run;
    }

    mp_obj_t res = mp_obj_new_bytes(out, n);
    m_free(out);
    return res;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_screenshot_obj, py_screenshot);

static mp_obj_t py_width(void)
{
    return mp_obj_new_int(TG_W);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_width_obj, py_width);

static mp_obj_t py_height(void)
{
    return mp_obj_new_int(TG_H);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_height_obj, py_height);

static mp_obj_t py_info(void)
{
    mp_obj_t dict = mp_obj_new_dict(6);
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_width), mp_obj_new_int(TG_W));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_height), mp_obj_new_int(TG_H));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_x_offset), mp_obj_new_int(TG_X_OFFSET));
    mp_obj_dict_store(dict, MP_OBJ_NEW_QSTR(MP_QSTR_y_offset), mp_obj_new_int(TG_Y_OFFSET));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_clock_hz), mp_obj_new_int(40 * 1000 * 1000));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_fb_bytes),
                      mp_obj_new_int(TG_W * TG_H * 2));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_info_obj, py_info);

static const mp_rom_map_elem_t tg_display_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_display)},
    {MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&py_init_obj)},
    {MP_ROM_QSTR(MP_QSTR_clear), MP_ROM_PTR(&py_clear_obj)},
    {MP_ROM_QSTR(MP_QSTR_blit_mono), MP_ROM_PTR(&py_blit_mono_obj)},
    {MP_ROM_QSTR(MP_QSTR_fill_rect), MP_ROM_PTR(&py_fill_rect_obj)},
    {MP_ROM_QSTR(MP_QSTR_pixel), MP_ROM_PTR(&py_pixel_obj)},
    {MP_ROM_QSTR(MP_QSTR_hline), MP_ROM_PTR(&py_hline_obj)},
    {MP_ROM_QSTR(MP_QSTR_vline), MP_ROM_PTR(&py_vline_obj)},
    {MP_ROM_QSTR(MP_QSTR_rect), MP_ROM_PTR(&py_rect_obj)},
    {MP_ROM_QSTR(MP_QSTR_text), MP_ROM_PTR(&py_text_obj)},
    {MP_ROM_QSTR(MP_QSTR_text_width), MP_ROM_PTR(&py_text_width_obj)},
    {MP_ROM_QSTR(MP_QSTR_flush), MP_ROM_PTR(&py_flush_obj)},
    {MP_ROM_QSTR(MP_QSTR_screenshot), MP_ROM_PTR(&py_screenshot_obj)},
    {MP_ROM_QSTR(MP_QSTR_width), MP_ROM_PTR(&py_width_obj)},
    {MP_ROM_QSTR(MP_QSTR_height), MP_ROM_PTR(&py_height_obj)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_info_obj)},
};
static MP_DEFINE_CONST_DICT(tg_display_globals, tg_display_globals_table);

const mp_obj_module_t tg_display_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&tg_display_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_display, tg_display_module);


/* ---------------------------------------------------------------------------
 * C-level API used by tg_shell (see tg_display.h). These are thin wrappers
 * around the same primitives the Python module exposes.
 * ------------------------------------------------------------------------- */

uint16_t *tg_disp_fb(void)
{
    return s_fb;
}

static SemaphoreHandle_t s_disp_lock;
static TaskHandle_t s_owner_task;   /* the task that opened the display */

/* While no app owns the screen only the shell task may draw: a python app that
 * somehow survived a hand-back can no longer fight the UI. */
bool tg_shell_app_active(void) __attribute__((weak));

static bool caller_may_draw(void)
{
    if (s_owner_task == NULL || xTaskGetCurrentTaskHandle() == s_owner_task) {
        return true;
    }
    if (tg_shell_app_active == NULL) {
        return true;
    }
    return tg_shell_app_active();
}
/* The shell task calls this at start-up: tg_disp_open() runs in the MicroPython
 * task (boot.py calls it), so the owner has to be rebound or every python draw
 * would look like the owner's. */
void tg_disp_bind_owner(void)
{
    s_owner_task = xTaskGetCurrentTaskHandle();
}

void tg_disp_open(void)
{
    s_owner_task = xTaskGetCurrentTaskHandle();
    tg_display_open();
}

void tg_disp_dirty(int x, int y, int w, int h)
{
    dirty_add(x, y, w, h);
}

/* One recursive mutex for the whole driver: the shell task and the MicroPython
 * thread both draw here, and two interleaved SPI transactions leave the panel
 * deaf until the next reset. */


static volatile uint32_t s_lock_misses;

static void disp_lock(void)
{
    /* Bounded wait: no task may hang on the panel forever. When the lock is held
     * for longer than this the caller simply skips the frame - a dropped frame is
     * always better than a wedged MicroPython host. */
    if (s_disp_lock != NULL) {
        if (xSemaphoreTakeRecursive(s_disp_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
            s_lock_misses++;
        }
    }
}

static bool disp_lock_ok(void)
{
    if (s_disp_lock == NULL) {
        return true;
    }
    if (xSemaphoreTakeRecursive(s_disp_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        return true;
    }
    s_lock_misses++;
    return false;
}

static void disp_unlock(void)
{
    if (s_disp_lock != NULL) {
        xSemaphoreGiveRecursive(s_disp_lock);
    }
}

void tg_disp_flush(void)
{
    if (!caller_may_draw()) {
        return;
    }
    disp_lock();
    tg_display_flush_internal();
    disp_unlock();
}

/* 贴一张 16 位位图。应用图标用这个：设备不做 PNG 解码，安装时已经转成 RGB565。
 * 与 fill 一样带裁剪和脏区，越界部分自动丢掉。 */
/* 贴一张带 1 位透明掩码的位图：掩码为 0 的像素不画，背景透出来。
 *
 * 图标必须走这条路：纯 RGB565 贴上去就是一个黑方块，盖在壁纸上很难看。 */
void tg_disp_bitmap_masked(int x, int y, int w, int h, const uint16_t *px, const uint8_t *mask)
{
    if (px == NULL || w <= 0 || h <= 0) {
        return;
    }
    if (mask == NULL) {
        tg_disp_bitmap(x, y, w, h, px);
        return;
    }
    if (!caller_may_draw()) {
        return;
    }
    disp_lock();
    for (int row = 0; row < h; row++) {
        const int dy = y + row;
        if (dy < 0 || dy >= TG_H) {
            continue;
        }
        for (int col = 0; col < w; col++) {
            const int idx = row * w + col;
            if ((mask[idx >> 3] & (0x80 >> (idx & 7))) == 0) {
                continue;
            }
            const int dx = x + col;
            if (dx < 0 || dx >= TG_W) {
                continue;
            }
            s_fb[(size_t)dy * TG_W + dx] = px[idx];
        }
    }
    dirty_add(x, y, w, h);
    disp_unlock();
}

/* 同一张掩码位图按整数倍缩小绘制：每 factor 个像素取一个，用于列表里的小行高。 */
void tg_disp_bitmap_masked_shrunk(int x, int y, int w, int h, int factor,
                                  const uint16_t *px, const uint8_t *mask)
{
    if (px == NULL || w <= 0 || h <= 0 || factor <= 1) {
        tg_disp_bitmap_masked(x, y, w, h, px, mask);
        return;
    }
    if (!caller_may_draw()) {
        return;
    }
    const int ow = w / factor;
    const int oh = h / factor;
    disp_lock();
    for (int row = 0; row < oh; row++) {
        const int dy = y + row;
        if (dy < 0 || dy >= TG_H) {
            continue;
        }
        for (int col = 0; col < ow; col++) {
            const int sx = col * factor;
            const int sy = row * factor;
            const int idx = sy * w + sx;
            if (mask != NULL && (mask[idx >> 3] & (0x80 >> (idx & 7))) == 0) {
                continue;
            }
            const int dx = x + col;
            if (dx < 0 || dx >= TG_W) {
                continue;
            }
            s_fb[(size_t)dy * TG_W + dx] = px[idx];
        }
    }
    dirty_add(x, y, ow, oh);
    disp_unlock();
}

void tg_disp_bitmap(int x, int y, int w, int h, const uint16_t *px)
{
    if (px == NULL || w <= 0 || h <= 0) {
        return;
    }
    if (!caller_may_draw()) {
        return;
    }
    disp_lock();
    for (int row = 0; row < h; row++) {
        const int dy = y + row;
        if (dy < 0 || dy >= TG_H) {
            continue;
        }
        for (int col = 0; col < w; col++) {
            const int dx = x + col;
            if (dx < 0 || dx >= TG_W) {
                continue;
            }
            s_fb[(size_t)dy * TG_W + dx] = px[row * w + col];
        }
    }
    dirty_add(x, y, w, h);
    disp_unlock();
}

void tg_disp_fill(int x, int y, int w, int h, uint16_t color)
{
    if (!caller_may_draw()) {
        return;
    }
    disp_lock();
    fill_rect_raw(x, y, w, h, color);
    disp_unlock();
}

void tg_disp_rect(int x, int y, int w, int h, uint16_t color)
{
    if (!caller_may_draw()) {
        return;
    }
    disp_lock();
    fill_rect_raw(x, y, w, 1, color);
    fill_rect_raw(x, y + h - 1, w, 1, color);
    fill_rect_raw(x, y, 1, h, color);
    fill_rect_raw(x + w - 1, y, 1, h, color);
    disp_unlock();
}

void tg_disp_text(int x, int y, const char *s, uint16_t fg, int bg, int scale)
{
    if (!caller_may_draw()) {
        return;
    }
    disp_lock();
    if (bg < 0) {
        draw_text_raw(x, y, s, fg, 0, scale, false);
    } else {
        draw_text_raw(x, y, s, fg, (uint16_t)bg, scale, true);
    }
    disp_unlock();
}

int tg_disp_text_width(const char *s, int scale)
{
    return text_width_raw(s, scale);
}
