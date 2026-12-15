/*
 * The audio output manager: every sound the device makes goes through here.
 *
 * Why. Until now each caller wrote to the I2S channel itself - the assistant its speech, the chime
 * its two notes, an application its own file - and each one was responsible for rates, for whether the
 * channel was enabled, and for not colliding with the others. That is how the log filled with
 * "i2s_channel_enable: the channel has already enabled or not initialized", how an application with
 * sound would freeze on its first write, and how two readers of one channel rebooted the board.
 *
 * Now there is one task that owns the output, and callers get a stream from it:
 *
 *   tg_ao_open("tts", 24000, TG_AO_PRIO_SPEECH) -> handle
 *   tg_ao_write(h, pcm, samples)                 blocks only while that stream's buffer is full
 *   tg_ao_drain(h)                               waits until its sound has been played
 *   tg_ao_close(h)
 *
 * The manager picks the highest-priority stream that has data, writes it, and when the streams
 * disagree about the rate it reconfigures the codec once, under its own lock. Nothing else in the
 * system touches the output channel.
 *
 * Mixing is deliberately not implemented: this is a headset for one person, two sounds at once are a
 * mistake rather than a feature, and integer mixing on a small core costs more than it is worth.
 * Priority plus the right to preempt gives the behaviour a wearer notices - speech interrupts music -
 * without the arithmetic.
 */
#include "tg_audio_out.h"

extern void tg_diag_mark(int stage);
extern int tg_audio_rate(void);   /* tg_audio.c: 声卡当前真实采样率 */

#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *AO_TAG = "tg_ao";

#define AO_MAX_STREAMS 3
#define AO_RING_FRAMES 8192     /* per stream: 512 ms at 16 kHz, 341 ms at 24 kHz */
#define AO_WRITE_FRAMES 512

typedef struct {
    bool used;
    bool closed;
    /* The task picks a stream, copies from its ring and writes to the codec. Closing that stream -
     * which is what happens when an application is revoked while the assistant takes over - used to
     * free the ring under the task's feet: a use-after-free, and the board reset. close waits for
     * in_use to fall. */
    volatile bool in_use;
    volatile bool closing;
    char name[12];
    int rate;
    int prio;
    /* The hardware runs at one fixed rate for the whole uptime. A stream asking for another rate is
     * converted here with a stateful linear interpolator. Changing the codec's rate at run time tears
     * down both I2S channels, and doing that while the wake engine holds the receive side resets the
     * board - which is what happened when the assistant started recording after the player had opened
     * the output at 16 kHz. */
    int32_t rs_step;
    int32_t rs_pos;
    int16_t rs_prev;
    int16_t *ring;
    volatile int head;
    volatile int tail;
    volatile bool playing;
    SemaphoreHandle_t lock;
    SemaphoreHandle_t data;
} ao_stream_t;

static ao_stream_t s_streams[AO_MAX_STREAMS];
/* Function pointers into tg_audio.c, set once from there: this file must not know how the codec is
 * opened, only that it can be. */
static int (*s_hw_open)(int rate);
static int (*s_hw_write)(const int16_t *pcm, int samples);
static void (*s_hw_close)(void);
static int s_hw_rate;
static SemaphoreHandle_t s_hw_lock;
static TaskHandle_t s_task;
static volatile bool s_running;
/** Samples handed to the codec since boot. This is the number that proves sound is
 *  actually leaving the device, as opposed to being queued and never played. */
static volatile unsigned long s_written_total;
/* 每轮混音有几路参与：2 路以上说明确实在同一块里求和（真混音），只有 1 路说明在交替。 */
static volatile unsigned s_blocks_multi;
static volatile unsigned s_blocks_one;

unsigned tg_ao_blocks_multi(void) { return s_blocks_multi; }
unsigned tg_ao_blocks_one(void) { return s_blocks_one; }

static int stream_free(void)
{
    for (int i = 0; i < AO_MAX_STREAMS; i++) {
        if (!s_streams[i].used) {
            return i;
        }
    }
    return -1;
}

static ao_stream_t *pick(void)
{
    ao_stream_t *best = NULL;
    for (int i = 0; i < AO_MAX_STREAMS; i++) {
        ao_stream_t *s = &s_streams[i];
        if (!s->used || s->closing || s->head == s->tail) {
            continue;
        }
        if (best == NULL || s->prio > best->prio) {
            best = s;
        }
    }
    return best;
}

static void ao_task(void *arg)
{
    (void)arg;
    /* The input side needs more room than the output side: a 24 kHz stream feeding a 16 kHz device needs
     * 1.5 input samples per output sample, and reading too few is what padded every block with silence. */
    static int16_t chunk[AO_WRITE_FRAMES * 2];
    static int16_t tmp[AO_WRITE_FRAMES];
    static int32_t acc[AO_WRITE_FRAMES];
    static int16_t out_buf[AO_WRITE_FRAMES];

    /* Two gains, the way a phone does it: the stream that matters plays at full level and everything else
     * is ducked underneath it instead of being paused or interleaved. 256 = 1.0, 80 is about 0.31. */
    enum { GAIN_FULL = 256, GAIN_DUCK = 80 };

    while (s_running) {
        /* ---- how many output frames can this pass produce, and who is loudest ---- */
        int top_prio = -1;
        ao_stream_t *first = NULL;
        for (int i = 0; i < AO_MAX_STREAMS; i++) {
            ao_stream_t *st = &s_streams[i];
            if (!st->used || st->closing || st->head == st->tail) {
                continue;
            }
            if (first == NULL) {
                first = st;
            }
            if (st->prio > top_prio) {
                top_prio = st->prio;
            }
        }
        if (first == NULL) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        /* ---- the output is opened once, at the first stream's rate, and stays there ---- */
        if (s_hw_rate == 0) {
            if (xSemaphoreTake(s_hw_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                /* 以声卡真实采样率为准：硬件常常在启动时已经按 16 kHz 打开（麦克风/唤醒），
                 * 而输出管理器此时才懒启动。之前直接把第一条流的速率（TTS 是 24 kHz）当成
                 * 硬件速率，24 kHz 流就不重采样、按 16 kHz 硬件放出来 -> 听起来慢放 1.5 倍。 */
                if (s_hw_open(0) == 0) {
                    const int real = tg_audio_rate();
                    s_hw_rate = (real > 0) ? real : first->rate;
                } else {
                    s_hw_rate = 0;
                }
                xSemaphoreGive(s_hw_lock);
            }
            if (s_hw_rate == 0) {
                ESP_LOGE(AO_TAG, "cannot open the output");
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            ESP_LOGI(AO_TAG, "output fixed at %d Hz", s_hw_rate);
        }

        /* ---- sum every stream that has data, each resampled to the device rate ---- */
        int produced = 0;
        int contrib = 0;
        for (int i = 0; i < AO_WRITE_FRAMES; i++) {
            acc[i] = 0;
        }

        for (int i = 0; i < AO_MAX_STREAMS; i++) {
            ao_stream_t *st = &s_streams[i];
            if (!st->used || st->closing || st->head == st->tail) {
                continue;
            }
            st->in_use = true;
            int frames = 0;
            /* How many input samples this stream needs to fill one output period. */
            int in_need = AO_WRITE_FRAMES;
            if (st->rate > s_hw_rate) {
                in_need = (int)(((int64_t)AO_WRITE_FRAMES * st->rate) / s_hw_rate) + 4;
                if (in_need > AO_WRITE_FRAMES * 2) {
                    in_need = AO_WRITE_FRAMES * 2;
                }
            }
            if (xSemaphoreTake(st->lock, pdMS_TO_TICKS(20)) == pdTRUE) {
                frames = st->tail - st->head;
                if (frames > in_need) {
                    frames = in_need;
                }
                for (int k = 0; k < frames; k++) {
                    chunk[k] = st->ring[(st->head + k) % AO_RING_FRAMES];
                }
                st->head += frames;
                if (st->head == st->tail) {
                    st->playing = false;
                }
                xSemaphoreGive(st->lock);
            }

            int n = 0;
            if (frames > 0) {
                if (st->rate == s_hw_rate) {
                    for (int k = 0; k < frames; k++) {
                        tmp[k] = chunk[k];
                    }
                    n = frames;
                } else {
                    /* 16.16 fixed point: how far the read head advances per output sample. */
                    const int32_t step = ((int32_t)st->rate << 16) / s_hw_rate;
                    if (st->rs_step != step) {
                        st->rs_step = step;
                        st->rs_pos = 0;
                        st->rs_prev = chunk[0];
                    }
                    int o = 0;
                    for (int k = 0; k < frames && o < AO_WRITE_FRAMES; k++) {
                        const int16_t cur = chunk[k];
                        while (st->rs_pos < (1 << 16) && o < AO_WRITE_FRAMES) {
                            const int32_t frac = st->rs_pos;
                            const int32_t mix = (int32_t)st->rs_prev * ((1 << 16) - frac) +
                                                (int32_t)cur * frac;
                            tmp[o++] = (int16_t)(mix >> 16);
                            st->rs_pos += step;
                        }
                        st->rs_pos -= (1 << 16);
                        st->rs_prev = cur;
                    }
                    n = o;
                }
            }
            st->in_use = false;
            if (frames > 0) {
                xSemaphoreGive(st->data);
            }
            if (n <= 0) {
                continue;
            }
            const int gain = (st->prio >= top_prio) ? GAIN_FULL : GAIN_DUCK;
            for (int k = 0; k < n; k++) {
                acc[k] += ((int32_t)tmp[k] * gain) / GAIN_FULL;
            }
            if (n > produced) {
                produced = n;
            }
            contrib++;
            st->playing = true;
        }

        if (produced <= 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        for (int i = 0; i < produced; i++) {
            const int32_t v = acc[i];
            if (v > 32767) {
                out_buf[i] = 32767;
            } else if (v < -32768) {
                out_buf[i] = -32768;
            } else {
                out_buf[i] = (int16_t)v;
            }
        }
        if (contrib >= 2) {
            s_blocks_multi++;
        } else if (contrib == 1) {
            s_blocks_one++;
        }
        const int wrote = s_hw_write(out_buf, produced);
        if (wrote > 0) {
            s_written_total += (unsigned long)wrote;
        }
        if (wrote != produced) {
            ESP_LOGW(AO_TAG, "write came back short (%d of %d)", wrote, produced);
        }
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

int tg_ao_start(int (*hw_open)(int), int (*hw_write)(const int16_t *, int), void (*hw_close)(void))
{
    tg_diag_mark(21);        /* opening the audio hardware */

    if (s_running) {
        return 0;
    }
    s_hw_open = hw_open;
    s_hw_write = hw_write;
    s_hw_close = hw_close;
    if (s_hw_lock == NULL) {
        s_hw_lock = xSemaphoreCreateMutex();
    }
    if (s_hw_lock == NULL) {
        return -1;
    }
    s_hw_rate = 0;
    s_running = true;
    if (xTaskCreate(ao_task, "tg_ao", 4096, NULL, 4, &s_task) != pdPASS) {
        s_running = false;
        return -1;
    }
    ESP_LOGI(AO_TAG, "output manager running");
    return 0;
}

int tg_ao_open(const char *name, int rate, int prio)
{
    if (!s_running || rate < 8000 || rate > 48000) {
        return -1;
    }
    const int idx = stream_free();
    if (idx < 0) {
        ESP_LOGE(AO_TAG, "no free stream for %s", name ? name : "?");
        return -1;
    }
    ao_stream_t *s = &s_streams[idx];
    memset(s, 0, sizeof(*s));
    s->ring = heap_caps_malloc(AO_RING_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s->lock = xSemaphoreCreateMutex();
    s->data = xSemaphoreCreateBinary();
    if (s->ring == NULL || s->lock == NULL || s->data == NULL) {
        ESP_LOGE(AO_TAG, "no memory for stream %s", name ? name : "?");
        if (s->ring != NULL) {
            heap_caps_free(s->ring);
        }
        if (s->lock != NULL) {
            vSemaphoreDelete(s->lock);
        }
        if (s->data != NULL) {
            vSemaphoreDelete(s->data);
        }
        return -1;
    }
    snprintf(s->name, sizeof(s->name), "%s", name ? name : "?");
    s->rate = rate;
    s->prio = prio;
    s->rs_step = 0;
    s->rs_pos = 0;
    s->rs_prev = 0;
    s->used = true;
    ESP_LOGI(AO_TAG, "opened %s at %d Hz (priority %d)", s->name, rate, prio);
    return idx;
}

int tg_ao_write(int h, const int16_t *pcm, int samples)
{
    if (h < 0 || h >= AO_MAX_STREAMS || !s_streams[h].used) {
        return -1;
    }
    ao_stream_t *s = &s_streams[h];
    int done = 0;
    while (done < samples) {
        int room;
        if (xSemaphoreTake(s->lock, pdMS_TO_TICKS(500)) != pdTRUE) {
            break;
        }
        room = AO_RING_FRAMES - (s->tail - s->head);
        if (room > samples - done) {
            room = samples - done;
        }
        for (int i = 0; i < room; i++) {
            s->ring[(s->tail + i) % AO_RING_FRAMES] = pcm[done + i];
        }
        s->tail += room;
        xSemaphoreGive(s->lock);
        if (room > 0) {
            done += room;
            if (s_task != NULL) {
                xTaskNotifyGive(s_task);
            }
        } else {
            /* The consumer only signals progress when it takes samples; a short wait here is the
             * back-pressure that keeps a caller from running away. */
            xSemaphoreTake(s->data, pdMS_TO_TICKS(20));
        }
    }
    return done;
}

int tg_ao_queued(int h)
{
    if (h < 0 || h >= AO_MAX_STREAMS || !s_streams[h].used) {
        return 0;
    }
    return s_streams[h].tail - s_streams[h].head;
}

void tg_ao_drain(int h)
{
    if (h < 0 || h >= AO_MAX_STREAMS || !s_streams[h].used) {
        return;
    }
    ao_stream_t *s = &s_streams[h];
    for (int i = 0; i < 2000 && s->head != s->tail; i++) {
        xSemaphoreTake(s->data, pdMS_TO_TICKS(10));
    }
}

void tg_ao_close(int h)
{
    if (h < 0 || h >= AO_MAX_STREAMS || !s_streams[h].used) {
        return;
    }
    ao_stream_t *s = &s_streams[h];
    tg_ao_drain(h);
    /* Nobody may touch the ring after this: wait for the task to leave it. */
    s->closing = true;
    for (int i = 0; i < 50 && s->in_use; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (s->ring != NULL) {
        heap_caps_free(s->ring);
    }
    if (s->lock != NULL) {
        vSemaphoreDelete(s->lock);
    }
    if (s->data != NULL) {
        vSemaphoreDelete(s->data);
    }
    ESP_LOGI(AO_TAG, "closed %s", s->name);
    memset(s, 0, sizeof(*s));
}

void tg_ao_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    for (int i = 0; i < 100 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    for (int i = 0; i < AO_MAX_STREAMS; i++) {
        if (s_streams[i].used) {
            tg_ao_close(i);
        }
    }
}

unsigned long tg_ao_written(void)
{
    return s_written_total;
}

int tg_ao_streams(void)
{
    int n = 0;
    for (int i = 0; i < AO_MAX_STREAMS; i++) {
        if (s_streams[i].used) {
            n++;
        }
    }
    return n;
}

void tg_ao_set_hw_rate(int rate)
{
    /* The codec was retuned by someone else. Everything the mixer resamples is measured against this
     * number, so it has to follow reality or the streams drift - which is heard as slowed-down, stuttering
     * audio when the assistant talks over an application. */
    if (rate > 0 && rate != s_hw_rate) {
        ESP_LOGW(AO_TAG, "device rate now %d Hz (was %d)", rate, s_hw_rate);
        for (int i = 0; i < AO_MAX_STREAMS; i++) {
            s_streams[i].rs_step = 0;        /* force a fresh read head for every stream */
            s_streams[i].rs_pos = 0;
        }
        s_hw_rate = rate;
    }
}

int tg_ao_hw_rate(void)
{
    return s_hw_rate;
}

const char *tg_ao_active(void)
{
    ao_stream_t *s = pick();
    return (s != NULL) ? s->name : "-";
}
