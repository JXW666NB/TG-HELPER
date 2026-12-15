/*
 * TG 智能台灯 L2 - C boot hook.
 *
 * Screen first: the panel and UI task come up before any peripheral init, so a driver that blocks or misbehaves
 * (I2S, RMT, encoder GPIO) can never leave the lamp with a black screen. Everything else runs in a late init task.
 *
 * Part of TGOS (MicroPython usermod) for the ESP32-S3 lamp board.
 */
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "tg_display/tg_display.h"
#include "tg_board.h"
#include "tg_lan/tg_lan.h"
#include "tg_l2_ui.h"
#include "tg_l2_lamp.h"
#include "tg_l2_audio.h"
#include "tg_l2_ai.h"
#include "tg_l2_wake.h"

static const char *TAG = "tg_l2";

static void late_init_task(void *arg)
{
    (void)arg;
    tg_audio_boot_init();
    ESP_LOGI(TAG, "late: audio done");
    tg_lamp_init();
    ESP_LOGI(TAG, "late: lamp done");
    tg_lan_start();
    ESP_LOGI(TAG, "late: lan started");
    /* esp-sr 唤醒词暂停使用（flash 高地址读取会触发 WDT 复位）；改用按钮触发对话。 */
    tg_l2_ai_start();
    ESP_LOGI(TAG, "late: assistant ready");
    vTaskDelete(NULL);
}

void tgos_boot_c(void)
{
    tg_disp_open();
    ESP_LOGI(TAG, "panel up: %dx%d, MADCTL=0x%02X, RST=%d", TG_W, TG_H, TG_MADCTL, TG_PIN_RST);
    ESP_LOGI(TAG, "starting TGOS splash");

    /* 屏幕优先：先把 UI 任务建起来，动画立刻跑 */
    tg_l2_ui_start();
    ESP_LOGI(TAG, "ui task launched");

    /* 其余外设放后台初始化，卡住也不影响画面 */
    xTaskCreate(late_init_task, "late_init", 8192, NULL, 4, NULL);
}
