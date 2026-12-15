/*
 * tg_l2_audio - I2S microphone + MAX98357A amplifier for the lamp.
 *
 * Wiring (as built):
 *   INMP441   VDD 3V3, L/R GND (left), SCK 6, WS 7, SD 8
 *   MAX98357A BCLK 13, LRC 14, DIN 12, SD 10 (high = enabled), GAIN 11 (high)
 *             power enable GPIO9 active LOW, GPIO46 high
 *
 * The first milestone is a short boot tone: if it is audible, the amp, its power enable and the I2S clock are all
 * correct, and the same path is later reused for TTS playback.
 *
 * Part of TGOS (MicroPython usermod) for the ESP32-S3 lamp.
 */
#include <string.h>
#include <math.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "driver/rmt_tx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "tg_board.h"
#include "tg_l2_audio.h"
#include "tg_l2_ui.h"
#include "tg_l2_ai.h"

static const char *TAG = "tg_audio";
static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx;
static int32_t s_mic_buf[1024];   /* 立体声帧：L,R 交错 */
static SemaphoreHandle_t s_mic_lock;

/* ---------------------------------------------------------------- mixer
 * One I2S TX, two PCM sources at 16 kHz mono:
 *   voice  : TTS / boot tone / wake chime (tg_audio_play_pcm, blocking until played)
 *   music  : streamed online music (tg_audio_music_write, background)
 * While voice is active the mixer lowers the music (duck) and sums it under TTS;
 * when paused/ASR, music samples stay in the ring and resume from the same position.
 */
#define MIX_RATE        32000
#define MIX_BLOCK       640
#define MIX_VOICE_RING  16384
#define MIX_MUSIC_RING  16384
#define MIX_MUSIC_GAIN  0.55f
#define MIX_DUCK_GAIN   0.22f

static int16_t *s_voice_ring;
static int16_t *s_music_ring;
static volatile uint32_t s_voice_w;
static volatile uint32_t s_voice_r;
static volatile uint32_t s_music_w;
static volatile uint32_t s_music_r;
static volatile bool s_mix_ok;
static volatile bool s_music_paused;
static volatile bool s_music_asr;
static volatile bool s_music_stopped = true;
static volatile uint32_t s_duck_hold_ms;

static void mixer_task(void *arg)
{
    (void)arg;
    int16_t out[MIX_BLOCK];
    float gain = 0.0f;
    while (true) {
        const uint32_t v_avail = s_voice_w - s_voice_r;
        const uint32_t m_avail = s_music_w - s_music_r;
        const bool m_hold = s_music_paused || s_music_asr || s_music_stopped;
        uint32_t vn = v_avail;
        if (vn > MIX_BLOCK) {
            vn = MIX_BLOCK;
        }
        uint32_t mn = m_hold ? 0 : m_avail;
        if (mn > MIX_BLOCK) {
            mn = MIX_BLOCK;
        }
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        const bool voice_active = (v_avail > 0);
        if (voice_active) {
            s_duck_hold_ms = now_ms + 250;
        }
        const bool ducking = voice_active || ((int32_t)(s_duck_hold_ms - now_ms) > 0);
        const float target = m_hold ? 0.0f : (ducking ? MIX_DUCK_GAIN : MIX_MUSIC_GAIN);
        gain += (target - gain) * 0.22f;
        for (int i = 0; i < MIX_BLOCK; i++) {
            int32_t v = (i < (int)vn) ? s_voice_ring[(s_voice_r + (uint32_t)i) & (MIX_VOICE_RING - 1)] : 0;
            int32_t m = (i < (int)mn) ? s_music_ring[(s_music_r + (uint32_t)i) & (MIX_MUSIC_RING - 1)] : 0;
            int32_t s = v + (int32_t)((float)m * gain);
            if (s > 32767) {
                s = 32767;
            } else if (s < -32768) {
                s = -32768;
            }
            out[i] = (int16_t)s;
        }
        s_voice_r += vn;
        s_music_r += mn;
        if (s_tx != NULL) {
            size_t written = 0;
            esp_err_t err = i2s_channel_write(s_tx, out, sizeof(out), &written, pdMS_TO_TICKS(500));
            if (err != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

int tg_audio_music_write(const int16_t *pcm, int samples)
{
    if (!s_mix_ok || pcm == NULL || samples <= 0) {
        return -1;
    }
    if (s_music_stopped || s_music_paused || s_music_asr) {
        return 0;
    }
    int done = 0;
    while (done < samples) {
        const uint32_t w = s_music_w;
        const uint32_t r = s_music_r;
        const int space = MIX_MUSIC_RING - (int)(w - r);
        if (space <= 0) {
            break;
        }
        int n = samples - done;
        if (n > space) {
            n = space;
        }
        if (n > 512) {
            n = 512;
        }
        for (int i = 0; i < n; i++) {
            s_music_ring[(w + (uint32_t)i) & (MIX_MUSIC_RING - 1)] = pcm[done + i];
        }
        s_music_w = w + (uint32_t)n;
        done += n;
    }
    return done;
}

void tg_audio_music_reset(void)
{
    s_music_r = s_music_w;
}

void tg_audio_music_set_stopped(int stopped)
{
    if (stopped) {
        s_music_stopped = true;
        s_music_r = s_music_w;
    } else {
        s_music_stopped = false;
    }
}

void tg_audio_music_set_paused(int user_paused, int asr_paused)
{
    s_music_paused = user_paused ? true : false;
    s_music_asr = asr_paused ? true : false;
}

static void amp_power_on(void)
{
#if TG_AMP_PWR >= 0
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << TG_AMP_PWR),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    gpio_set_level((gpio_num_t)TG_AMP_PWR, 0);   /* active low */
#endif
#if TG_AMP_MISC >= 0
    gpio_config_t m = {
        .pin_bit_mask = (1ULL << TG_AMP_MISC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&m);
    gpio_set_level((gpio_num_t)TG_AMP_MISC, 1);
#endif
#if TG_AMP_SD >= 0
    gpio_config_t sd = {
        .pin_bit_mask = (1ULL << TG_AMP_SD),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&sd);
    gpio_set_level((gpio_num_t)TG_AMP_SD, 1);    /* enabled */
#endif
#if TG_AMP_GAIN >= 0
    gpio_config_t gn = {
        .pin_bit_mask = (1ULL << TG_AMP_GAIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&gn);
    gpio_set_level((gpio_num_t)TG_AMP_GAIN, 1);
#endif
    vTaskDelay(pdMS_TO_TICKS(20));
}

static void amp_init(void)
{
    amp_power_on();
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.auto_clear = true;
    esp_err_t ec = i2s_new_channel(&chan, &s_tx, NULL);
    ESP_LOGI(TAG, "audio: channel err=%d", (int)ec);
    if (ec != ESP_OK) {
        ESP_LOGW(TAG, "I2S TX channel failed");
        s_tx = NULL;
        return;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(32000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)TG_AMP_BCLK,
            .ws = (gpio_num_t)TG_AMP_LRC,
            .dout = (gpio_num_t)TG_AMP_DIN,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    esp_err_t e1 = i2s_channel_init_std_mode(s_tx, &std);
    ESP_LOGI(TAG, "audio: std mode err=%d", (int)e1);
    esp_err_t e2 = (e1 == ESP_OK) ? i2s_channel_enable(s_tx) : e1;
    ESP_LOGI(TAG, "audio: enable err=%d", (int)e2);
    if (e1 != ESP_OK || e2 != ESP_OK) {
        ESP_LOGW(TAG, "I2S TX init failed");
        s_tx = NULL;
        return;
    }
    ESP_LOGI(TAG, "amp ready: BCLK%d LRC%d DIN%d, SD%d, gain%d", TG_AMP_BCLK, TG_AMP_LRC,
             TG_AMP_DIN, TG_AMP_SD, TG_AMP_GAIN);
}

void tg_audio_play_pcm(const int16_t *pcm, int samples)
{
    if (s_tx == NULL || pcm == NULL || samples <= 0) {
        return;
    }
    if (!s_mix_ok || s_voice_ring == NULL) {
        /* fallback (mixer unavailable): old direct I2S path */
        size_t written = 0;
        i2s_channel_write(s_tx, pcm, (size_t)samples * sizeof(int16_t), &written, pdMS_TO_TICKS(500));
        return;
    }
    /* Queue into the voice ring and block until the mixer has played it; this keeps
     * TTS/boot-tone sequencing blocking while letting music mix under the voice. */
    int done = 0;
    while (done < samples) {
        const uint32_t w = s_voice_w;
        const uint32_t r = s_voice_r;
        const int space = MIX_VOICE_RING - (int)(w - r);
        if (space <= 0) {
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        int n = samples - done;
        if (n > space) {
            n = space;
        }
        if (n > 1024) {
            n = 1024;
        }
        for (int i = 0; i < n; i++) {
            s_voice_ring[(w + (uint32_t)i) & (MIX_VOICE_RING - 1)] = pcm[done + i];
        }
        s_voice_w = w + (uint32_t)n;
        done += n;
    }
    const uint32_t target = s_voice_w;
    const int64_t t0 = esp_timer_get_time();
    while ((int32_t)(s_voice_r - target) < 0) {
        if (esp_timer_get_time() - t0 > 10000000LL) {
            ESP_LOGW(TAG, "voice wait timeout");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

/* 开机音效：柔和的 C 大调上行琶音（C5→E5→G5→C6），带泛音和两次短回声，
 * 比原来 660Hz 单音"哔"一声好听，也不吵。总长约 1.05 秒。 */
static void boot_tone(void)
{
    const int rate = 32000;
    const int total_ms = 1080;
    const int n = rate * total_ms / 1000;
    int16_t *buf = (int16_t *)heap_caps_malloc((size_t)n * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return;
    }
    memset(buf, 0, (size_t)n * sizeof(int16_t));
    const float f[4] = { 523.25f, 659.25f, 783.99f, 1046.50f };   /* C5 E5 G5 C6 */
    const int start_ms[4] = { 0, 105, 210, 330 };
    const int dur_ms[4] = { 360, 360, 360, 560 };
    const float amp[4] = { 0.55f, 0.55f, 0.60f, 0.70f };
    const float k2pi = 6.2831853f;
    for (int k = 0; k < 4; k++) {
        const int i0 = rate * start_ms[k] / 1000;
        const int cnt = rate * dur_ms[k] / 1000;
        for (int i = 0; i < cnt && i0 + i < n; i++) {
            const float t = (float)i / (float)rate;
            const float tm = (float)i * 1000.0f / (float)rate;
            /* 起音 8ms 淡入 + 指数衰减，结尾 12ms 淡出防爆音 */
            float env = (1.0f - expf(-tm / 6.0f)) * expf(-tm / ((float)dur_ms[k] * 0.55f));
            if (i > cnt - rate * 12 / 1000) {
                env *= (float)(cnt - i) / (float)(rate * 12 / 1000);
            }
            const float ph = k2pi * f[k] * t;
            const float v = sinf(ph) + 0.28f * sinf(2.0f * ph) + 0.10f * sinf(3.0f * ph);
            buf[i0 + i] = (int16_t)(buf[i0 + i] + amp[k] * env * v * 9000.0f);
        }
    }
    /* 两次短回声，让声音更"有空间感"（不刺耳） */
    const int d1 = rate * 90 / 1000;
    const int d2 = rate * 180 / 1000;
    for (int i = n - 1; i >= d2; i--) {
        buf[i] = (int16_t)(buf[i] + 0.18f * buf[i - d1] + 0.08f * buf[i - d2]);
    }
    for (int done = 0; done < n; done += 640) {
        int len = n - done;
        if (len > 640) {
            len = 640;
        }
        tg_audio_play_pcm(buf + done, len);
    }
    heap_caps_free(buf);
}

/* ESP32-S3 devkits carry a WS2812 on GPIO48 that latches a random colour while the pin floats: send one black
 * frame so the board stays dark. */
static void onboard_led_off(void)
{
    rmt_channel_handle_t ch = NULL;
    rmt_encoder_handle_t enc = NULL;
    rmt_tx_channel_config_t cfg = {
        .gpio_num = 48, .clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10000000,
        .mem_block_symbols = 48, .trans_queue_depth = 1,
    };
    if (rmt_new_tx_channel(&cfg, &ch) != ESP_OK) {
        return;
    }
    const rmt_bytes_encoder_config_t bec = {
        .bit0 = { .level0 = 1, .duration0 = 4, .level1 = 0, .duration1 = 8 },
        .bit1 = { .level0 = 1, .duration0 = 8, .level1 = 0, .duration1 = 4 },
        .flags = { .msb_first = 1 },
    };
    if (rmt_new_bytes_encoder(&bec, &enc) != ESP_OK || rmt_enable(ch) != ESP_OK) {
        return;
    }
    const uint8_t black[3] = {0, 0, 0};
    rmt_transmit_config_t tx = { .loop_count = 0 };
    rmt_transmit(ch, enc, black, 3, &tx);
    rmt_tx_wait_all_done(ch, 50);
    ESP_LOGI(TAG, "onboard led off");
}

static void tone_loop_task(void *arg)
{
    (void)arg;
    int16_t buf[320];
    int t = 0;
    while (true) {
        const int n = 320;
        for (int i = 0; i < n; i++) {
            const float ph = 2.0f * 3.14159265f * 1000.0f * (float)(t + i) / 16000.0f;
            buf[i] = (int16_t)(sinf(ph) * 8000.0f);
        }
        tg_audio_play_pcm(buf, n);
        t += n;
        vTaskDelay(pdMS_TO_TICKS(2500));
        ESP_LOGI(TAG, "tone loop tick");
    }
}


static void mic_init(void)
{
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    if (i2s_new_channel(&chan, NULL, &s_rx) != ESP_OK) {
        ESP_LOGW(TAG, "I2S RX channel failed");
        s_rx = NULL;
        return;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)TG_MIC_BCLK,
            .ws = (gpio_num_t)TG_MIC_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = (gpio_num_t)TG_MIC_DIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    if (i2s_channel_init_std_mode(s_rx, &std) != ESP_OK || i2s_channel_enable(s_rx) != ESP_OK) {
        ESP_LOGW(TAG, "I2S RX init failed");
        s_rx = NULL;
        return;
    }
    ESP_LOGI(TAG, "mic ready: BCLK%d WS%d SD%d", TG_MIC_BCLK, TG_MIC_WS, TG_MIC_DIN);
}

/* 采集 samples 个 16bit 单声道样本；INMP441 输出 24bit 左对齐在 32bit 槽里，右移 16 位取高 16 位。 */
int tg_audio_record(int16_t *out, int samples)
{
    if (s_rx == NULL || out == NULL || samples <= 0) {
        return 0;
    }
    if (s_mic_lock == NULL) {
        s_mic_lock = xSemaphoreCreateMutex();
    }
    if (xSemaphoreTake(s_mic_lock, pdMS_TO_TICKS(1500)) != pdTRUE) {
        return 0;
    }
    int done = 0;
    while (done < samples) {
        int n = samples - done;
        if (n > 160) {
            n = 160;
        }
        size_t got = 0;
        esp_err_t rerr = i2s_channel_read(s_rx, s_mic_buf, (size_t)n * sizeof(int32_t) * 2, &got, pdMS_TO_TICKS(200));
        static int dbg_n;
        if (dbg_n < 10) {
            ESP_LOGI(TAG, "mic-read dbg: err=%s got=%u want=%u", esp_err_to_name(rerr), (unsigned)got, (unsigned)(n * 8));
            dbg_n++;
        }
        if (rerr != ESP_OK) {
            /* ESP_ERR_TIMEOUT 很常见：请求的块比 DMA 一次交付的多，只有前半部分到了。
             * 只要 got > 0 就把这部分当有效数据，不能当成失败丢掉（否则等于完全录不到音）。 */
            if (rerr == ESP_ERR_TIMEOUT && got > 0) {
                /* 直接用这批数据 */
            } else {
                ESP_LOGW(TAG, "mic read err %s (got %u)", esp_err_to_name(rerr), (unsigned)got);
                i2s_channel_disable(s_rx);
                if (i2s_channel_enable(s_rx) == ESP_OK) {
                    rerr = i2s_channel_read(s_rx, s_mic_buf, (size_t)n * sizeof(int32_t) * 2, &got, pdMS_TO_TICKS(300));
                }
                if (rerr != ESP_OK || got == 0) {
                    break;
                }
            }
        }
        if (got == 0) {
            break;
        }
        /* INMP441 的 L/R 脚决定音频落在左还是右声道：立体声读回来，选能量大的那一路，
         * 这样不管 L/R 接 GND（左）还是悬空/接 3V3（右）都能收到声音。 */
        const int frames = (int)(got / (sizeof(int32_t) * 2));
        int peak_l = 0, peak_r = 0;
        for (int i = 0; i < frames; i++) {
            const int32_t l = s_mic_buf[i * 2];
            const int32_t r = s_mic_buf[i * 2 + 1];
            const int al = l < 0 ? -l : l;
            const int ar = r < 0 ? -r : r;
            if (al > peak_l) peak_l = al;
            if (ar > peak_r) peak_r = ar;
        }
        const bool use_right = peak_r > peak_l;
        /* INMP441 实际输出电平很高（实测直接缩到 16bit 会 RMS -10 dBFS 全程削顶），
         * 这里 >>13 再叠加去直流偏置，实测 RMS 约 -30 dBFS，语音识别才正常。 */
        int32_t mean = 0;
        for (int i = 0; i < frames; i++) {
            mean += s_mic_buf[i * 2 + (use_right ? 1 : 0)] >> 13;
        }
        if (frames > 0) {
            mean /= frames;
        }
        for (int i = 0; i < frames; i++) {
            int32_t v = (s_mic_buf[i * 2 + (use_right ? 1 : 0)] >> 13) - mean;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            out[done + i] = (int16_t)v;
        }
        static int ch_dbg;
        if (ch_dbg < 5) {
            ESP_LOGI(TAG, "mic channel: L=%d R=%d -> %s", peak_l, peak_r, use_right ? "R" : "L");
            ch_dbg++;
        }
        done += frames;
        if (frames == 0) {
            break;
        }
    }
    xSemaphoreGive(s_mic_lock);
    return done;
}

/* 短按编码器 -> 独立任务里录 2 秒并打印电平（放在编码器任务里会因栈太小而重启）。 */
static void record_task(void *arg)
{
    (void)arg;
    const int samples = 16000 * 2;
    int16_t *buf = (int16_t *)malloc((size_t)samples * sizeof(int16_t));
    if (buf == NULL) {
        ESP_LOGE(TAG, "AI: no heap for %d samples", samples);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "AI: recording 2 s from mic ...");
    const int got = tg_audio_record(buf, samples);
    int peak = 0;
    long long sq = 0;
    for (int i = 0; i < got; i++) {
        const int v = buf[i] < 0 ? -buf[i] : buf[i];
        if (v > peak) peak = v;
        sq += (long long)buf[i] * buf[i];
    }
    const int rms = got ? (int)sqrt((double)sq / got) : 0;
    ESP_LOGI(TAG, "AI: mic samples=%d peak=%d rms=%d", got, peak, rms);
    vTaskDelay(pdMS_TO_TICKS(1200));
    tg_l2_ui_ai_state(0, 0);
    free(buf);
    vTaskDelete(NULL);
}

static volatile bool s_ai_busy;

static void ai_turn_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "AI: turn task started");
    tg_l2_ai_converse();
    s_ai_busy = false;
    vTaskDelete(NULL);
}

void tg_ai_wake_request(void)
{
    if (s_ai_busy) {
        ESP_LOGI(TAG, "AI: busy, ignoring press");
        return;
    }
    s_ai_busy = true;
    TaskHandle_t h = NULL;
    /* 栈必须在内部 RAM：TLS/ASR 过程中会做 flash 读（证书/NVS），缓存关闭时访问 PSRAM 栈会直接复位。
     * 小智也是把任务栈放在内部 RAM 的。 */
    BaseType_t ok = xTaskCreate(ai_turn_task, "ai_turn", 24576, NULL, 5, &h);
    if (ok != pdPASS) {
        s_ai_busy = false;
        ESP_LOGE(TAG, "AI: turn task create failed (internal=%u psram=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
}

static void delayed_tone_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(3000));
    if (s_tx != NULL) {
        boot_tone();
        ESP_LOGI(TAG, "boot tone played");
    }
    vTaskDelete(NULL);
}

void tg_audio_boot_init(void)
{
    ESP_LOGI(TAG, "audio: enter");
    amp_init();
    ESP_LOGI(TAG, "audio: step1 amp done");
    if (s_tx != NULL) {
        s_voice_ring = (int16_t *)heap_caps_malloc(MIX_VOICE_RING * sizeof(int16_t),
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_music_ring = (int16_t *)heap_caps_malloc(MIX_MUSIC_RING * sizeof(int16_t),
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_voice_ring != NULL && s_music_ring != NULL) {
            s_mix_ok = true;
            s_voice_w = s_voice_r = 0;
            s_music_w = s_music_r = 0;
            if (xTaskCreate(mixer_task, "audio_mix", 4096, NULL, 6, NULL) != pdPASS) {
                ESP_LOGW(TAG, "mixer task create failed, falling back to direct I2S");
                s_mix_ok = false;
            }
        } else {
            ESP_LOGW(TAG, "mixer rings alloc failed, falling back to direct I2S");
        }
    }
    ESP_LOGI(TAG, "audio: mixer=%s", s_mix_ok ? "on (TTS duck + ASR pause + music)" : "off");
    mic_init();
    ESP_LOGI(TAG, "audio: step2 mic done");
    onboard_led_off();
    ESP_LOGI(TAG, "audio: step3 led done");
    if (s_tx != NULL) {
        xTaskCreate(delayed_tone_task, "boot_tone", 4096, NULL, 3, NULL);
    }
    ESP_LOGI(TAG, "audio: boot init done (tone deferred)");
}

/* ---------------- 眼镜 tg_audio 的最小适配（tg_sr / assistant 用） ---------------- */

static void (*s_level_src)(int *rms, int *peak);
static int s_last_read_err;

bool tg_audio_init(int rate)
{
    (void)rate;
    return true;
}

bool tg_audio_restart(int rate)
{
    (void)rate;
    return true;
}

void tg_audio_release(void)
{
}

void tg_audio_rx_ensure(void)
{
}

void tg_audio_set_level_source(void (*fn)(int *rms, int *peak))
{
    s_level_src = fn;
}

int tg_audio_capture(int16_t *dst, int samples)
{
    const int got = tg_audio_record(dst, samples);
    s_last_read_err = (got < samples) ? -1 : 0;
    if (got > 0 && s_level_src != NULL) {
        int peak = 0;
        long long sq = 0;
        for (int i = 0; i < got; i++) {
            const int v = dst[i] < 0 ? -dst[i] : dst[i];
            if (v > peak) peak = v;
            sq += (long long)dst[i] * dst[i];
        }
        int rms = got ? (int)sqrt((double)sq / got) : 0;
        int pk = peak;
        s_level_src(&rms, &pk);
    }
    return got;
}

int tg_audio_last_read_error(void)
{
    return s_last_read_err;
}

/* assistant 还没搬过来前的占位：唤醒检测用它判断"AI 是否正在对话" */
bool tg_ai_running(void)
{
    return false;
}
