/*
 * tg_l2_lamp - the lamp's two actuators: a 10-LED WS2812 strip and a 0-180 degree servo.
 *
 * Both are driven from the control state that tg_lan keeps (power / brightness / angle / colour), so TG Home, the
 * phone app and a future N1 gateway all reach the same code path.
 *
 *   strip  : GPIO4 via RMT (no timer conflict with the servo)
 *   servo  : GPIO5 via LEDC, 50 Hz, 0.5-2.5 ms pulse, boots at 0 degrees as requested
 *
 * Part of TGOS (MicroPython usermod) for the ESP32-S3 lamp.
 */
#include <string.h>

#include "esp_log.h"
#include "driver/rmt_tx.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_timer.h"
#include "driver/gpio.h"

#include "tg_board.h"
#include "tg_l2_lamp.h"
#include "tg_l2_music.h"

static const char *TAG = "tg_lamp";

#define LED_COUNT 10
#define RMT_RES_HZ 10000000      /* 0.1 us per tick */
#define SERVO_FREQ 50
#define SERVO_TIMER LEDC_TIMER_1
#define SERVO_CHANNEL LEDC_CHANNEL_1

static rmt_channel_handle_t s_rmt;
static rmt_encoder_handle_t s_enc;
static bool s_strip_ok;
static bool s_servo_ok;

static int s_power = 1;
static int s_brightness = 60;
static int s_angle = 180;
static char s_color_name[16] = "warm";   /* 0 deg is the lowest tilt on this mount, so the lamp boots pointing up */
static uint8_t s_rgb[3] = {255, 180, 120};   /* warm white default */

/* --------------------------------------------------------------- WS2812 */

static void strip_write(void)
{
    if (!s_strip_ok) {
        return;
    }
    const int scale = s_power ? (s_brightness * 255) / 100 : 0;
    uint8_t grb[LED_COUNT * 3];
    for (int led = 0; led < LED_COUNT; led++) {
        /* WS2812 wants green first, then red, then blue */
        grb[led * 3 + 0] = (uint8_t)((s_rgb[1] * scale) / 255);
        grb[led * 3 + 1] = (uint8_t)((s_rgb[0] * scale) / 255);
        grb[led * 3 + 2] = (uint8_t)((s_rgb[2] * scale) / 255);
    }
    rmt_transmit_config_t tx = { .loop_count = 0 };
    if (rmt_transmit(s_rmt, s_enc, grb, sizeof(grb), &tx) != ESP_OK) {
        ESP_LOGW(TAG, "strip transmit failed");
    }
    rmt_tx_wait_all_done(s_rmt, 100);
    /* WS2812 latches after 50 us of low; the RMT line idles low, so a short delay is enough */
    vTaskDelay(pdMS_TO_TICKS(1));
}

static void strip_init(void)
{
    rmt_tx_channel_config_t cfg = {
        .gpio_num = TG_LED_STRIP_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_RES_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 2,
    };
    if (rmt_new_tx_channel(&cfg, &s_rmt) != ESP_OK) {
        ESP_LOGW(TAG, "WS2812 channel failed on GPIO%d", TG_LED_STRIP_GPIO);
        return;
    }
    /* 0.1 us per tick: 0 = 0.4/0.8 us, 1 = 0.8/0.4 us, MSB first */
    const rmt_bytes_encoder_config_t enc = {
        .bit0 = { .level0 = 1, .duration0 = 4, .level1 = 0, .duration1 = 8 },
        .bit1 = { .level0 = 1, .duration0 = 8, .level1 = 0, .duration1 = 4 },
        .flags = { .msb_first = 1 },
    };
    if (rmt_new_bytes_encoder(&enc, &s_enc) != ESP_OK) {
        ESP_LOGW(TAG, "WS2812 encoder failed");
        return;
    }
    if (rmt_enable(s_rmt) != ESP_OK) {
        ESP_LOGW(TAG, "WS2812 enable failed");
        return;
    }
    s_strip_ok = true;
    ESP_LOGI(TAG, "WS2812 ready: %d LEDs on GPIO%d", LED_COUNT, TG_LED_STRIP_GPIO);
}

/* ---------------------------------------------------------------- servo */

static void servo_set(int deg)
{
    if (!s_servo_ok) {
        return;
    }
    if (deg < 0) {
        deg = 0;
    } else if (deg > 180) {
        deg = 180;
    }
    /* 0.5 ms .. 2.5 ms over 0..180 deg, in 16-bit LEDC duty at 50 Hz */
    const int us = 500 + (deg * 2000) / 180;
    const uint32_t duty = (uint32_t)(((uint64_t)us * 16383) / 20000);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, SERVO_CHANNEL, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, SERVO_CHANNEL);
    ESP_LOGI(TAG, "servo: deg=%d pulse=%dus duty=%u", deg, us, (unsigned)duty);
}

static void servo_init(void)
{
    ledc_timer_config_t t = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = SERVO_TIMER,
        .duty_resolution = (ledc_timer_bit_t)14,
        .freq_hz = SERVO_FREQ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&t) != ESP_OK) {
        ESP_LOGW(TAG, "servo timer failed");
        return;
    }
    ledc_channel_config_t c = {
        .gpio_num = TG_SERVO_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = SERVO_CHANNEL,
        .timer_sel = SERVO_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    if (ledc_channel_config(&c) != ESP_OK) {
        ESP_LOGW(TAG, "servo channel failed on GPIO%d", TG_SERVO_GPIO);
        return;
    }
    s_servo_ok = true;
    servo_set(s_angle);
    ESP_LOGI(TAG, "servo ready on GPIO%d (14-bit @50Hz), parked at %d deg", TG_SERVO_GPIO);
}

/* ------------------------------------------------------------------- API */

/* 把当前灯状态读出去（供 AI 的 lamp_state 工具使用）。 */
void tg_lamp_get_state(int *power, int *brightness, int *angle, const char **color)
{
    if (power != NULL) {
        *power = s_power;
    }
    if (brightness != NULL) {
        *brightness = s_brightness;
    }
    if (angle != NULL) {
        *angle = s_angle;
    }
    if (color != NULL) {
        *color = s_color_name;
    }
}

void tg_lamp_apply(int power, int brightness, int angle, const char *color)
{
    if (color != NULL) {
        snprintf(s_color_name, sizeof(s_color_name), "%s", color);
    }
    if (power >= 0) {
        s_power = power ? 1 : 0;
    }
    if (brightness >= 0) {
        s_brightness = brightness < 0 ? 0 : (brightness > 100 ? 100 : brightness);
    }
    if (angle >= 0) {
        s_angle = angle < 0 ? 0 : (angle > 180 ? 180 : angle);
    }
    if (color != NULL) {
        if (strcmp(color, "warm") == 0) {
            s_rgb[0] = 255; s_rgb[1] = 180; s_rgb[2] = 120;
        } else if (strcmp(color, "cool") == 0) {
            s_rgb[0] = 180; s_rgb[1] = 210; s_rgb[2] = 255;
        } else if (strcmp(color, "red") == 0) {
            s_rgb[0] = 255; s_rgb[1] = 0; s_rgb[2] = 0;
        } else if (strcmp(color, "green") == 0) {
            s_rgb[0] = 0; s_rgb[1] = 255; s_rgb[2] = 0;
        } else if (strcmp(color, "blue") == 0) {
            s_rgb[0] = 0; s_rgb[1] = 0; s_rgb[2] = 255;
        } else if (strcmp(color, "white") == 0) {
            s_rgb[0] = 255; s_rgb[1] = 255; s_rgb[2] = 255;
        }
    }
    strip_write();
    servo_set(s_angle);
    ESP_LOGI(TAG, "lamp: power=%d brightness=%d angle=%d colour=%s", s_power, s_brightness, s_angle,
             color ? color : "-");
}


/* -------------------------------------------------- 旋转编码器（HW-040） */

static volatile int s_enc_delta;
static volatile int s_enc_edges;
static int s_enc_acc;      /* 余数累计：保证每一格都走 10 度，不丢边缘 */
static volatile int s_enc_btn;
static int s_enc_prev;
static int64_t s_enc_last_btn_us;

/* 纯轮询解码：不占用 GPIO ISR 服务（板上有驱动先装了它，导致启动卡死）。
 * 人手的转速远低于 500 Hz，2 ms 一次采样足够，而且抖动更少。 */
/* 编码器交互（按用户要求）：
 *   短按（<600ms，且按住期间没转）   -> 唤醒 AI
 *   按住并旋转                        -> 调亮度（5%/格）
 *   长按（>=1.2s，且没转）            -> 开/关灯（避免误触关灯）
 *   不按键旋转                        -> 调角度（10°/格）
 */
extern void tg_ai_wake_request(void) __attribute__((weak));

extern bool tg_l2_ui_ai_visible(void) __attribute__((weak));
extern void tg_l2_ui_ai_scroll(int detents) __attribute__((weak));
extern void tg_l2_ui_ai_touch(void) __attribute__((weak));

extern bool tg_l2_ui_ai_visible(void) __attribute__((weak));
extern void tg_l2_ui_ai_scroll(int detents) __attribute__((weak));
extern void tg_l2_ui_ai_page(int on) __attribute__((weak));
extern void tg_l2_ui_ai_exit(void) __attribute__((weak));
extern void tg_l2_ui_ai_state(int state, int level) __attribute__((weak));
extern void tg_l2_ui_ai_touch(void) __attribute__((weak));
extern void tg_l2_ai_listen_start(void) __attribute__((weak));
extern void tg_l2_ai_listen_stop(void) __attribute__((weak));
extern void tg_l2_ai_ui_open(void) __attribute__((weak));

static bool ai_page_on(void)
{
    return tg_l2_ui_ai_visible != NULL && tg_l2_ui_ai_visible();
}

static void ai_open_page(void)
{
    if (tg_l2_ai_ui_open != NULL) {
        tg_l2_ai_ui_open();
    } else if (tg_l2_ui_ai_page != NULL) {
        tg_l2_ui_ai_page(1);
        if (tg_l2_ui_ai_state != NULL) {
            tg_l2_ui_ai_state(0, 0);
        }
    }
}

static void ai_close_page(void)
{
    if (tg_l2_ui_ai_exit != NULL) {
        tg_l2_ui_ai_exit();
    } else if (tg_l2_ui_ai_page != NULL) {
        tg_l2_ui_ai_page(0);
    }
    if (tg_l2_ui_ai_state != NULL) {
        tg_l2_ui_ai_state(0, 0);
    }
}

static void encoder_task(void *arg)
{
    (void)arg;
    int prev = (gpio_get_level((gpio_num_t)TG_ENC_A) << 1) | gpio_get_level((gpio_num_t)TG_ENC_B);
    int sw_prev = 1;
    int64_t press_us = 0;
    bool long_fired = false;
    bool pending = false;       /* home single click waiting to see if a double click follows */
    int64_t pending_us = 0;
    bool second_press = false;  /* this press started while a pending single click was waiting */
    while (true) {
        const int a = gpio_get_level((gpio_num_t)TG_ENC_A);
        const int b = gpio_get_level((gpio_num_t)TG_ENC_B);
        const int now_ab = (a << 1) | b;
        int steps = 0;
        if (now_ab != prev) {
            static const int8_t table[4][4] = {
                {0, -1, 1, 0}, {1, 0, 0, -1}, {-1, 0, 0, 1}, {0, 1, -1, 0},
            };
            s_enc_acc += table[prev][now_ab];
            prev = now_ab;
            steps = s_enc_acc / 4;
            if (steps != 0) {
                s_enc_acc -= steps * 4;
            }
        }

        const int sw = gpio_get_level((gpio_num_t)TG_ENC_SW);
        const int64_t now_us = esp_timer_get_time();

        if (sw_prev == 1 && sw == 0) {           /* 按下 */
            press_us = now_us;
            long_fired = false;
            if (pending && !ai_page_on()) {
                second_press = true;
            }
        }

        /* 长按 500ms 立即开始录音（不等松开）；只在助手页内有效。
         * 主页长按不设 long_fired，否则松开时会走进 push-to-talk 分支，主页长按开关灯
         * （held >= 600ms）永远执行不到。 */
        if (sw == 0 && ai_page_on() && !long_fired && press_us != 0 && (now_us - press_us) >= 500000) {
            long_fired = true;
            if (tg_l2_ai_listen_start != NULL) {
                tg_l2_ai_listen_start();
                ESP_LOGI(TAG, "button: push-to-talk start");
            }
        }

        if (steps != 0) {
            if (ai_page_on()) {
                if (tg_l2_ui_ai_scroll != NULL) {
                    tg_l2_ui_ai_scroll(steps);
                }
                if (tg_l2_ui_ai_touch != NULL) {
                    tg_l2_ui_ai_touch();
                }
            } else if (sw == 0) {                /* 按住旋转 = 亮度 */
                int bright = s_brightness + steps * 5;
                if (bright < 5) bright = 5;
                if (bright > 100) bright = 100;
                if (bright != s_brightness) {
                    s_brightness = bright;
                    if (!s_power) {
                        s_power = 1;
                    }
                    strip_write();
                    ESP_LOGI(TAG, "encoder brightness=%d", s_brightness);
                }
            } else {                             /* 直接旋转 = 灯头角度 */
                int angle = s_angle + steps * 10;
                if (angle < 0) angle = 0;
                if (angle > 180) angle = 180;
                if (angle != s_angle) {
                    s_angle = angle;
                    servo_set(s_angle);
                    ESP_LOGI(TAG, "encoder angle=%d", s_angle);
                }
            }
        }

        if (sw_prev == 0 && sw == 1) {           /* 松开 */
            const int64_t held = now_us - press_us;
            if (long_fired) {
                pending = false;
                second_press = false;
                if (tg_l2_ai_listen_stop != NULL) {
                    tg_l2_ai_listen_stop();
                }
                ESP_LOGI(TAG, "button: push-to-talk stop (%ld ms)", (long)(held / 1000));
            } else if (held < 600000) {          /* 短按 */
                if (ai_page_on()) {
                    ai_close_page();
                    pending = false;
                    second_press = false;
                    ESP_LOGI(TAG, "button: assistant closed");
                } else if (second_press) {
                    /* 主页快速双击：暂停 / 继续音乐 */
                    pending = false;
                    second_press = false;
                    const bool changed = tg_l2_music_toggle();
                    ESP_LOGI(TAG, "button: double-click music toggle changed=%d", (int)changed);
                } else {
                    pending = true;
                    pending_us = now_us;
                    ESP_LOGI(TAG, "button: single click pending (double-click = music pause/play)");
                }
            } else if (!ai_page_on()) {          /* 主页长按 = 开关灯 */
                pending = false;
                second_press = false;
                s_power = s_power ? 0 : 1;
                strip_write();
                ESP_LOGI(TAG, "button: power=%d", s_power);
            }
        }
        /* A single short click on the home page opens the assistant after the double-click window. */
        if (pending && sw_prev == 1 && sw == 1 && (now_us - pending_us) >= 350000) {
            pending = false;
            second_press = false;
            if (!ai_page_on()) {
                ai_open_page();
                ESP_LOGI(TAG, "button: assistant opened (single click)");
            }
        }
        sw_prev = sw;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}


void tg_lamp_encoder_start(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << TG_ENC_A) | (1ULL << TG_ENC_B) | (1ULL << TG_ENC_SW),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    xTaskCreate(encoder_task, "lamp_enc", 3072, NULL, 3, NULL);
    ESP_LOGI(TAG, "encoder ready (polled): A=%d B=%d SW=%d, 10 deg/detent", TG_ENC_A, TG_ENC_B, TG_ENC_SW);
}

int tg_lamp_get_angle(void)
{
    return s_angle;
}

int tg_lamp_get_power(void)
{
    return s_power;
}

int tg_lamp_get_brightness(void)
{
    return s_brightness;
}

void tg_lamp_init(void)
{
    strip_init();
    servo_init();
    strip_write();
    tg_lamp_encoder_start();
}
