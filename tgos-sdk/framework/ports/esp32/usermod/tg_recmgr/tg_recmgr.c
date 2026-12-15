/* 录音管理者：系统里唯一碰麦克风与录音文件的地方。
 *
 * 为什么要有它：录音原本长在 tg_apps 里，于是"谁在录"变成了"哪个界面在录"——
 * 界面一关就得停，界面和助手同时用麦克风时各自为政，/ctl 和角标还要各写一套状态读取。
 * 现在录音是一个独立服务：界面只是它的一层显示，退出页面不影响录制，其它进程读同一份变量。
 */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "tg_recmgr.h"
#include "tg_audio.h"
#include "tg_devmgr.h"
#include "tg_storage.h"
#include "tg_paths.h"

static const char *TAG = "tg_recmgr";

#define REC_RATE        16000
#define REC_CHUNK       1024          /* samples per capture, 64 ms */
#define REC_FLUSH       32768         /* bytes buffered before a card write */
#define REC_SLICE        8192         /* one card write is 8 KB: a 32 KB write held the interpreter for
                                       * ~175 ms, and /ctl plus the UI queued behind it. Slices give the
                                       * service a chance to serve other requests between them. */
#define REC_HEADER      44

static TaskHandle_t s_task;
static SemaphoreHandle_t s_lock;

static volatile bool s_run;           /* the task should keep going */
static volatile int s_state;          /* tg_rec_state_t */
static volatile int s_bytes;
static volatile int s_rx_loops;    /* capture attempts */
static volatile int s_rx_zero;     /* attempts that returned nothing */
static volatile int s_rx_samples;  /* samples actually received */
static volatile int s_seconds;
static volatile int s_started_ms;     /* duration counted while not paused */
static char s_path[64];
static char s_reason[40];
static volatile int s_time_base_us;
static volatile int s_paused_at_us;

static void set_state(tg_rec_state_t st, const char *reason)
{
    s_state = (int)st;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        snprintf(s_reason, sizeof(s_reason), "%s", reason ? reason : "");
        xSemaphoreGive(s_lock);
    }
}

static void wav_header(unsigned char *out, int rate)
{
    const int channels = 1, bits = 16;
    const int align = channels * bits / 8;
    const int data_size = 0;                 /* filled in by the reader's tolerance; players accept 0 */
    memcpy(out, "RIFF", 4);
    const int riff = 36 + data_size;
    memcpy(out + 4, &riff, 4);
    memcpy(out + 8, "WAVEfmt ", 8);
    const int fmt = 16;
    memcpy(out + 16, &fmt, 4);
    const short pcm = 1;
    memcpy(out + 20, &pcm, 2);
    memcpy(out + 22, &channels, 2);
    memcpy(out + 24, &rate, 4);
    const int byte_rate = rate * align;
    memcpy(out + 28, &byte_rate, 4);
    memcpy(out + 32, &align, 2);
    memcpy(out + 34, &bits, 2);
    memcpy(out + 36, "data", 4);
    memcpy(out + 40, &data_size, 4);
}

static void rec_next_name(char *out, int cap)
{
    for (int n = 1; n < 10000; n++) {
        snprintf(out, cap, "%s/REC_%04d.wav", TG_DIR_RECORDINGS, n);
        char probe[8];
        if (tg_storage_read_at(out, probe, sizeof(probe), 0, sizeof(probe)) < 0) {
            return;                          /* missing file: this is the name */
        }
    }
    snprintf(out, cap, "%s/REC_9999.wav", TG_DIR_RECORDINGS);
}

/* One append per buffer.
 *
 * Splitting it into 8 KB slices was tried to shorten the time the interpreter task spends inside the file
 * system: the extra requests turn into more queue round-trips, a storage request hit its fifteen second
 * timeout mid-recording, and the board reset. The single append is the configuration that was measured
 * stable, so it stays. Making the card write cheap needs a different design (a writer task with its own
 * queue and a bigger buffer), not more requests. */
static bool rec_write_slices(const char *buf, int len)
{
    return tg_storage_append_file(s_path, buf, len) >= 0;
}

static void rec_task(void *arg)
{
    (void)arg;
    int16_t *pcm = heap_caps_malloc(REC_CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    char *buf = heap_caps_malloc(REC_FLUSH, MALLOC_CAP_SPIRAM);
    static const int mic_rate = REC_RATE;
    if (pcm == NULL || buf == NULL) {
        heap_caps_free(pcm);
        heap_caps_free(buf);
        set_state(TG_REC_ERROR, "内存不足");
        s_run = false;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    int used = 0;
    while (s_run) {
        /* 让路的两种情况：编解码器不在 16 kHz（助手播报是 24 kHz，采到的样本会被当 16 kHz 写入），
         * 或者麦克风被更高优先级（助手回合）持有。后者也保护了卡：回合期间它自己也在读写文件，
         * 而 FATFS 不可重入。 */
        /* Only the codec rate forces a pause now. The microphone itself is shared through the hub (the
         * recorder reads its own sub-stream), and the earlier "must yield while the assistant uses the
         * card" rule was a workaround for a card whose IO rail was not powered - that fault is fixed, so
         * recording and an assistant turn now run at the same time. */
        const bool yield = tg_audio_rate() != REC_RATE;
        if (yield) {
            if (s_state != (int)TG_REC_PAUSED) {
                set_state(TG_REC_PAUSED, "编解码器速率不同");
                s_paused_at_us = (int)esp_timer_get_time();
                ESP_LOGW(TAG, "录音暂停：编解码器 %d Hz", tg_audio_rate());
            }
            if (tg_dev_acquire_prio("mic", "recorder", &mic_rate, TG_DEV_PRIO_RECORDER) != 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (s_state == (int)TG_REC_PAUSED) {
            /* 暂停期间不计入时长 */
            s_time_base_us += (int)esp_timer_get_time() - s_paused_at_us;
            set_state(TG_REC_RECORDING, "");
            ESP_LOGI(TAG, "录音继续");
        }

        s_rx_loops++;
        const int got = tg_audio_capture_sub(1, pcm, REC_CHUNK);
        if (got <= 0) {
            s_rx_zero++;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        s_rx_samples += got;
        const int bytes = got * (int)sizeof(int16_t);
        if (used + bytes > REC_FLUSH) {
            if (!rec_write_slices(buf, used)) {
                set_state(TG_REC_ERROR, "写卡失败");
                s_run = false;
                break;
            }
            s_bytes += used;
            used = 0;
        }
        memcpy(buf + used, pcm, bytes);
        used += bytes;
        s_seconds = ((int)esp_timer_get_time() - s_time_base_us) / 1000000;
    }
    if (used > 0) {
        if (rec_write_slices(buf, used)) {
            s_bytes += used;
        }
    }
    heap_caps_free(pcm);
    heap_caps_free(buf);
    tg_dev_release("mic", "recorder");
    s_task = NULL;
    ESP_LOGI(TAG, "录音结束：%s，%d 字节", s_path, s_bytes);
    vTaskDelete(NULL);
}

static void lock_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}

bool tg_rec_begin(void)
{
    lock_init();
    if (s_task != NULL) {
        return true;                       /* already recording */
    }
    char path[64];
    rec_next_name(path, sizeof(path));
    unsigned char header[REC_HEADER];
    wav_header(header, REC_RATE);
    if (tg_storage_write_file(path, (const char *)header, REC_HEADER) < 0) {
        set_state(TG_REC_ERROR, tg_storage_no_card() ? "无卡：录音无法保存" : "无法创建文件");
        return false;
    }
    snprintf(s_path, sizeof(s_path), "%s", path);
    s_bytes = 0;
    s_seconds = 0;
    s_time_base_us = (int)esp_timer_get_time();
    s_paused_at_us = 0;
    s_run = true;
    set_state(TG_REC_RECORDING, "");
    if (xTaskCreate(rec_task, "tg_rec", 4096, NULL, 4, &s_task) != pdPASS) {
        s_run = false;
        s_task = NULL;
        set_state(TG_REC_ERROR, "任务创建失败");
        return false;
    }
    ESP_LOGI(TAG, "开始录音：%s", s_path);
    return true;
}

void tg_rec_end(void)
{
    if (s_task == NULL) {
        return;
    }
    s_run = false;
    for (int i = 0; i < 300 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    set_state(TG_REC_IDLE, "");
}

void tg_rec_status(tg_rec_status_t *out)
{
    if (out == NULL) {
        return;
    }
    out->state = (tg_rec_state_t)s_state;
    out->seconds = s_seconds;
    out->bytes = s_bytes;
    out->rate = REC_RATE;
    lock_init();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(out->path, sizeof(out->path), "%s", s_path);
        snprintf(out->reason, sizeof(out->reason), "%s", s_reason);
        xSemaphoreGive(s_lock);
    } else {
        out->path[0] = 0;
        out->reason[0] = 0;
    }
}

bool tg_rec_active(void)
{
    return s_task != NULL;
}

int tg_rec_seconds(void)
{
    return s_seconds;
}

int tg_rec_bytes(void)
{
    return s_bytes;
}

const char *tg_rec_path(void)
{
    return s_path;
}

int tg_rec_badge(char *buf, int cap)
{
    if (s_task == NULL || buf == NULL || cap <= 0) {
        return 0;
    }
    snprintf(buf, cap, "%02d:%02d", s_seconds / 60, s_seconds % 60);
    return 1;
}void tg_rec_stats(int *loops, int *zero, int *samples, int *rate, int *state)
{
    if (loops) *loops = s_rx_loops;
    if (zero) *zero = s_rx_zero;
    if (samples) *samples = s_rx_samples;
    if (rate) *rate = tg_audio_rate();
    if (state) *state = s_state;
}


