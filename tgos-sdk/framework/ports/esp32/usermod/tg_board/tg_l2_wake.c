/*
 * tg_l2_wake - local wake word for the lamp, using the glasses' esp-sr MultiNet engine.
 *
 * The engine itself (tg_sr) is copied unchanged from the glasses: it registers the same phrases ("提吉AI" and the
 * ASR-friendly variants) and reports a hit. This file only owns the lamp-specific loop: pull 20 ms of audio from the
 * I2S microphone, feed the engine, and start the AI request when a phrase is accepted.
 *
 * Part of TGOS (MicroPython usermod) for the ESP32-S3 lamp.
 */
#include <string.h>
#include <math.h>

#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "tg_sr/tg_sr.h"
#include "tg_l2_audio.h"
#include "tg_audio/tg_audio.h"
#include "tg_l2_wake.h"
#include "tg_l2_ui.h"

static const char *TAG = "tg_wake";

/* 唤醒成功后的短提示音，让用户知道台灯"听到了" */
static void wake_chime(void)
{
    int16_t buf[240];
    for (int k = 0; k < 2; k++) {
        const int freq = k ? 1320 : 990;
        for (int i = 0; i < 240; i++) {
            const float ph = 2.0f * 3.14159265f * (float)freq * (float)i / 16000.0f;
            buf[i] = (int16_t)(sinf(ph) * 4000.0f);
        }
        tg_audio_play_pcm(buf, 240);
    }
}

static void wake_task(void *arg)
{
    (void)arg;
    static int16_t pcm[320];
    int ready_reported = 0;
    int64_t last_hit_us = 0;
    while (true) {
        const int got = tg_audio_capture(pcm, 320);
        if (got > 0) {
            tg_sr_feed(pcm, got);
        }
        int ready = 0, hits = 0, score = 0, phr = 0;
        tg_sr_status(&ready, &hits, &score, &phr);
        if (ready && !ready_reported) {
            ready_reported = 1;
            ESP_LOGI(TAG, "wake engine ready, listening for the wake word");
        }
        if (tg_sr_take_hit()) {
            const int64_t now_us = esp_timer_get_time();
            if (now_us - last_hit_us > 4000000) {   /* 冷却 4 秒：防止提示音/回声又把引擎打醒 */
                last_hit_us = now_us;
                tg_l2_ui_ai_state(1, 0);
                ESP_LOGI(TAG, "WAKE: phrase '%s' score %d", tg_sr_phrase(phr), score);
                tg_ai_wake_request();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* esp-sr 载入 2.5MB 模型时会让被订阅的任务阻塞，直接触发任务看门狗复位。
 * 载入放在这个任务里做，先把自身从看门狗注销，载完再加回来。 */
static void sr_loader_task(void *arg)
{
    (void)arg;
    /* 参照小智/esp-sr 已知坑：模型从 flash mmap 解析时可能长时间阻塞，先把看门狗放宽，
     * 等系统启动完成（30 秒、Wi-Fi 已连）再加载，避免与开机初始化抢 flash 缓存。 */
    ESP_LOGI(TAG, "sr: waiting 30 s before model load");
    vTaskDelay(pdMS_TO_TICKS(30000));
    esp_task_wdt_config_t cfg_w = { .timeout_ms = 10000, .idle_core_mask = 0, .trigger_panic = false };
    esp_task_wdt_reconfigure(&cfg_w);
    ESP_LOGI(TAG, "sr: model load start");
    const int64_t t0 = esp_timer_get_time();
    tg_sr_start();
    ESP_LOGI(TAG, "sr: model load returned after %d ms", (int)((esp_timer_get_time() - t0) / 1000));
    esp_task_wdt_config_t cfg_n = { .timeout_ms = CONFIG_ESP_TASK_WDT_TIMEOUT_S * 1000, .idle_core_mask = 0, .trigger_panic = false };
    esp_task_wdt_reconfigure(&cfg_n);
    xTaskCreate(wake_task, "lamp_wake", 6144, NULL, 2, NULL);
    ESP_LOGI(TAG, "sr: load task done, wake task started");
    vTaskDelete(NULL);
}

void tg_l2_wake_start(void)
{
    xTaskCreate(sr_loader_task, "sr_load", 8192, NULL, 2, NULL);
    ESP_LOGI(TAG, "wake: loader scheduled (30 s delay)");
}


void tg_l2_wake_start_disabled(void)
{
    ESP_LOGW(TAG, "wake engine disabled in this build");
}
