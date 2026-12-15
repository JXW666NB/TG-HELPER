/* Decoding runs here, never in the HTTP task.
 *
 * The first attempt at H.264 decoding called the decoder straight from the /mp4frame handler. When a decode
 * stalled, the handler stalled with it: no reply, no /ctl, the console was gone and the board had to be reset.
 * A subsystem that can block must not share a task with anything that has to stay responsive.
 *
 * So this task owns the decoder and the demuxer. Callers post one job and wait with a deadline. If a job
 * misses its deadline the task is declared wedged, the job fails, and nothing else is affected: the decoder is
 * not used again for this boot rather than being torn down mid-decode, which would corrupt the heap.
 */

#include <string.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"

#include "tg_dec.h"
#include "../tg_mp4/tg_mp4.h"
#include "../tg_h264/tg_h264.h"
#include "../tg_mem/tg_mem.h"

static const char *TAG = "tg_dec";

#define DEC_DEADLINE_MS 3000
/* Internal RAM the decoder needs before it is allowed to start, from a measurement rather than a guess.
 *
 * The standalone test decoded 12 frames with these numbers:
 *     internal 555511 -> 537543   (about 18 KB, mostly the handle and small tables)
 *     PSRAM   33551716 -> 33470784 (about 81 KB: the picture buffers live in PSRAM, not internal)
 * So 24 KB internal is a reasonable floor with headroom; the earlier 160 KB figure was invented and refused to
 * decode on a board that had plenty of PSRAM for the actual work. */
/* With the reserve handed back before the decoder opens, this is what has to be available for its
 * picture buffers to land in internal RAM rather than PSRAM. */
#define TG_DEC_MIN_INTERNAL (96 * 1024)

typedef enum {
    JOB_IDLE = 0,
    JOB_POSTED,
    JOB_DONE,
    JOB_FAILED,
} job_state_t;

static struct {
    SemaphoreHandle_t lock;
    job_state_t state;
    char path[96];
    int frame;
    int stream_w, stream_h;
    int result_bytes;
    bool wedged;
    uint32_t jobs;
    uint32_t fails;
    uint32_t last_ms;
    uint32_t worst_ms;
} s_job;

static uint16_t *s_out;             /* RGB565 result, always 160x80 */
static uint8_t *s_sample;
static TaskHandle_t s_task;

static void dec_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_job.lock, portMAX_DELAY);
        const bool posted = (s_job.state == JOB_POSTED);
        const int frame = s_job.frame;
        char path[96];
        memcpy(path, s_job.path, sizeof(path));
        xSemaphoreGive(s_job.lock);
        if (!posted) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        const int64_t t0 = esp_timer_get_time();
        int64_t dt_ms = 0;
        bool ok = false;

        /* The decoder allocates its picture buffers in internal RAM and does not check the result: with the
         * product's ~34 KB free it took a load access fault on the first frame. The standalone test had 550 KB
         * free, which is why the same code decoded fine there. Refuse instead of crashing, and say how much is
         * available - that number is the requirement. */
        size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        /* Plan A: when internal memory is short, the wake engine is torn down for the duration of the decode and
         * built again afterwards. It is the only subsystem holding a large enough internal workspace, and a
         * video frame is a deliberate act while listening is a background one - so it gives way. */
        bool sr_suspended = false;
        if (int_free < TG_DEC_MIN_INTERNAL) {
            extern bool tg_sr_unload(void);
            extern bool tg_sr_load(void);
            if (tg_sr_unload()) {
                sr_suspended = true;
                int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                ESP_LOGW(TAG, "wake engine suspended for the decode: internal %u", (unsigned)int_free);
            }
        }
        if (int_free < TG_DEC_MIN_INTERNAL) {
            if (sr_suspended) {
                extern bool tg_sr_load(void);
                tg_sr_load();
            }
            ESP_LOGW(TAG, "refusing to decode: internal %u free, need %u", (unsigned)int_free,
                     (unsigned)TG_DEC_MIN_INTERNAL);
            xSemaphoreTake(s_job.lock, portMAX_DELAY);
            s_job.jobs++;
            s_job.fails++;
            s_job.result_bytes = 0;
            s_job.state = JOB_FAILED;
            xSemaphoreGive(s_job.lock);
            continue;
        }
        ESP_LOGW(TAG, "job start: frame %d (internal %u, psram %u)", frame, (unsigned)int_free,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        if (tg_mp4_open(path)) {
            ESP_LOGW(TAG, "mp4 open ok");
            tg_mp4_info_t info;
            if (tg_mp4_info(&info) && info.width > 0 && info.height > 0) {
                if (s_sample == NULL) {
                    s_sample = tg_mem_alloc("dec.sample", 64 * 1024, MALLOC_CAP_SPIRAM);
                }
                if (s_out == NULL) {
                    s_out = tg_mem_alloc("dec.picture", 160 * 80 * 2, MALLOC_CAP_SPIRAM);
                }
                if (s_sample != NULL && s_out != NULL && tg_h264_open()) {
                    ESP_LOGW(TAG, "decoder opened, %dx%d, %u samples", info.width, info.height, (unsigned)info.frames);
                    /* Parameter sets, then frames up to the one asked for (P frames depend on their
                     * predecessors, so there is no seeking without keyframe bookkeeping). */
                    int splen = 0, pplen = 0;
                    const uint8_t *sps = tg_mp4_sps(&splen);
                    const uint8_t *pps = tg_mp4_pps(&pplen);
                    if (sps && splen > 0) {
                        tg_h264_nal_ex(sps, splen, info.width, info.height);
                    }
                    if (pps && pplen > 0) {
                        tg_h264_nal_ex(pps, pplen, info.width, info.height);
                    }
                    /* Feed samples until the wanted picture appears, not "frame + 1" samples.
                     *
                     * A sample is one access unit and not every access unit is a picture: the first sample of the
                     * test file is an SEI NAL, and the IDR arrives in the next one. Bounding the loop by the frame
                     * index therefore stopped before the first picture existed, which is why frame 0 never
                     * decoded. */
                    int pictures = 0;
                    for (uint32_t i = 0; i < info.frames; i++) {
                        const int n = tg_mp4_read_sample(i, s_sample, 64 * 1024);
                        if (n <= 0) {
                            break;
                        }
                        const int fr = tg_h264_feed_sample(s_sample, n, info.nal_length_size,
                                                           info.width, info.height);
                        if (i < 3) {
                            ESP_LOGW(TAG, "sample %u: %d bytes -> feed %d, pictures now %d", (unsigned)i, n, fr, pictures);
                        }
                        if (fr > 0) {
                            pictures++;
                        }
                        if (pictures > frame) {
                            break;
                        }
                    }
                    ESP_LOGW(TAG, "stack left %u bytes", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * 4));
                    ESP_LOGW(TAG, "decode loop done: %d pictures (internal %u, psram %u)",
                             pictures,
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                    if (pictures > 0 && tg_h264_to_rgb565(s_out, 160, 80)) {
                        ok = true;
                    }
                    tg_h264_close();
                }
            }
            tg_mp4_close();
        } else {
            ESP_LOGW(TAG, "mp4 open failed");
        }

        dt_ms = (esp_timer_get_time() - t0) / 1000;

        xSemaphoreTake(s_job.lock, portMAX_DELAY);
        s_job.jobs++;
        s_job.last_ms = (uint32_t)dt_ms;
        if (dt_ms > (int64_t)s_job.worst_ms) {
            s_job.worst_ms = (uint32_t)dt_ms;
        }
        s_job.result_bytes = ok ? 160 * 80 * 2 : 0;
        s_job.state = ok ? JOB_DONE : JOB_FAILED;
        if (!ok) {
            s_job.fails++;
        }
        xSemaphoreGive(s_job.lock);

        if (sr_suspended) {
            extern bool tg_sr_load(void);
            tg_sr_load();
        }

        if (dt_ms > DEC_DEADLINE_MS) {
            ESP_LOGE(TAG, "job took %d ms (deadline %d); decoder marked wedged",
                     (long long)dt_ms, DEC_DEADLINE_MS);
            xSemaphoreTake(s_job.lock, portMAX_DELAY);
            s_job.wedged = true;
            xSemaphoreGive(s_job.lock);
        }
        /* Let the idle task and everything else breathe between frames. */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

bool tg_dec_start(void)
{
    if (s_job.lock != NULL) {
        return true;
    }
    s_job.lock = xSemaphoreCreateMutex();
    if (s_job.lock == NULL) {
        return false;
    }
    /* 16 KB: the software decoder's call chain is deep, and a stack overflow inside it surfaces as a load
     * access fault rather than an obvious stack error - which is what the product build kept hitting while the
     * same stream decoded fine on a task with more headroom. */
    if (xTaskCreatePinnedToCore(dec_task, "tg_dec", 16 * 1024, NULL, tskIDLE_PRIORITY + 1, &s_task, 0) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the decode task");
        return false;
    }
    ESP_LOGI(TAG, "decode task up (deadline %d ms, stack %d KB)", DEC_DEADLINE_MS, 16);
    return true;
}

bool tg_dec_wedged(void)
{
    return s_job.wedged;
}

/* Post a job and wait for it, at most timeout_ms. Returns the byte count written into out, or 0. */
int tg_dec_frame(const char *path, int frame, uint16_t *out, int timeout_ms)
{
    if (s_job.lock == NULL || s_job.wedged || out == NULL) {
        return 0;
    }
    xSemaphoreTake(s_job.lock, portMAX_DELAY);
    if (s_job.state == JOB_POSTED) {          /* previous job still running: refuse rather than queue */
        xSemaphoreGive(s_job.lock);
        return -1;
    }
    snprintf(s_job.path, sizeof(s_job.path), "%s", path);
    s_job.frame = frame;
    s_job.result_bytes = 0;
    s_job.state = JOB_POSTED;
    xSemaphoreGive(s_job.lock);

    const int64_t t0 = esp_timer_get_time();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(12));
        xSemaphoreTake(s_job.lock, portMAX_DELAY);
        const job_state_t st = s_job.state;
        const int bytes = s_job.result_bytes;
        xSemaphoreGive(s_job.lock);
        if (st == JOB_DONE) {
            memcpy(out, s_out, (size_t)bytes);
            return bytes;
        }
        if (st == JOB_FAILED) {
            return 0;
        }
        if ((esp_timer_get_time() - t0) / 1000 > timeout_ms) {
            return -2;                        /* still running: the caller answers instead of waiting */
        }
    }
}

void tg_dec_report(char *out, int cap)
{
    snprintf(out, cap, "{\"jobs\":%u,\"fails\":%u,\"last_ms\":%u,\"worst_ms\":%u,\"wedged\":%d}",
             (unsigned)s_job.jobs, (unsigned)s_job.fails, (unsigned)s_job.last_ms,
             (unsigned)s_job.worst_ms, s_job.wedged ? 1 : 0);
}
