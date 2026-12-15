/*
 * tg_sr - the wake word, done by the vendor engine instead of our own tiny model.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * Why this exists: the 12k parameter DS-CNN in tg_kws scores any human speech at 0.99.
 * Fan noise and video audio woke it dozens of times an hour, and a fine tune with 1252 of
 * those recordings only moved both classes together - a model that size cannot separate
 * "someone is talking" from "the wearer said the phrase". Espressif's MultiNet is the same
 * class of engine the commercial assistants run: a large acoustic model plus a language
 * model over a phrase list.
 *
 * The phrase list is ours, defined in this file, so "TGAI" needs no cloud training - that
 * is what the wake word customization service would otherwise be doing. Phrases are written
 * as Chinese characters whose pronunciation matches how the letters are said in Chinese.
 */
#include "../tg_mem/tg_mem.h"
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "../tg_audio/tg_audio.h"
#include "esp_heap_caps.h"

#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "model_path.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"

#include "tg_sr.h"
#include "tg_audio.h"

static const char *TAG = "tg_sr";
static srmodel_list_t *s_models;
static char *s_model_buf;      /* the packed model image, in PSRAM */
static int s_recoveries;   /* consecutive microphone recoveries */
static volatile int s_reset_pending;   /* the decoder must start clean once listening resumes */
static volatile int s_paused;   /* the assistant owns the microphone meanwhile */
/* Set by the listen task around the one region that touches the model's buffers. The restart used
 * to wait a fixed 60 ms and hope; when the wait was not enough the model was destroyed while an FFT
 * was still running on it, and the board took a load access fault in Core 0's FFT code. */
static volatile bool s_task_busy;
static volatile bool s_task_idle_ack;
static SemaphoreHandle_t s_dec_lock;    /* one decoder call at a time */
static float s_det_threshold = 0.05f;   /* measured: 0.05 wakes about twice as often as 0.10
                                      * at the level the microphone actually delivers, with no
                                      * false wake in a minute of silence */
static volatile unsigned s_sr_chunks;
static volatile unsigned s_sr_loud;
static volatile int s_sr_level;
static volatile int s_last_prob;

/* Command ids are ours; every phrase below means the same thing. */
enum {
    CMD_WAKE = 1,
};

/* How the letters T, G, A, I are actually pronounced by a Chinese speaker: ti-ji-ei-ai.
 * Several spellings of the same sound are listed because the language model is more
 * forgiving when it is given a few variants. */
/* Phoneme spellings injected with esp_mn_commands_phoneme_add(). The alphabet is the one in
 * esp-sr's tool/multinet_g2p.py: T=/t/, m=/iy/, q=/jh/, d=/ey/, i=/ay/, g=/ih/, f=/eh/.
 * The standard form is what the G2P produces for "TGAI" on its own; the others are the same
 * letters run together the way fast speech actually sounds. */
static const char *const WAKE_PHRASES[] = {
    /* Pinyin, for the Chinese model: the wearer says the four letters the way a Chinese speaker
     * does, which lands on these syllables. Fast speech swallows the /ei/, hence the variants. */
    "ti ji ai",
    "ti ji ei ai",
    "ti jie ai",
    "tiji ai",
};
static const char *const WAKE_PHONEMES[] = {
    "Tm qm d i",
    "T m q m i",
    "T m q d",
    "T g q g f i",
};



static char s_model_name[64];   /* kept so the model can be recreated after a restart */
static model_iface_data_t *s_model;
static const esp_mn_iface_t *s_mn;
static int s_chunk;
static volatile int s_hits;
/* The four letters are matched one at a time, in order, inside a short window: a single
 * letter is a short word the model handles well, while the connected "TGAI" scores 0.000.
 */
static int s_seq_step;
static int64_t s_seq_us;
#define SR_SEQ_GAP_US (2 * 1000 * 1000)
static volatile int s_last_score;      /* 0..1000 of the accepted phrase */
static volatile int s_last_phrase;     /* index in WAKE_PHRASES */
static volatile int s_ready;
static volatile int s_pending;         /* accepted phrases not yet collected */
static TaskHandle_t s_task;
static TaskHandle_t s_bring_up_task;
static int16_t *s_pcm;                 /* one detect chunk, PSRAM */
static int16_t s_pcm_buf[2048];   /* one detect chunk (512 samples used) */


/* The microphone on this board is dominated by mains hum and rumble: a measurement of raw
 * captures showed 36-68 units at 50/100/150 Hz against 3-10 units across 300-3000 Hz where
 * speech lives. The decoder was reading hum, which is why the wake word only landed a few
 * times in dozens of tries. Two first order high-pass sections push that energy down before
 * anything reaches the model. */
/* Make-up gain applied only after the high-pass sections. */
#define SR_POSTGAIN 1.0f
static volatile float s_hp_a = 0.96f;   /* tunable at run time: the corner trades hum
                                        * rejection against the consonants of the wake word */
static float s_hp_x1[2];
static float s_hp_y1[2];

static void sr_highpass(int16_t *pcm, int n)
{
    const float a = s_hp_a;                 /* corner near 100 Hz at 16 kHz */
    for (int pass = 0; pass < 2; pass++) {
        float x1 = s_hp_x1[pass];
        float y1 = s_hp_y1[pass];
        for (int i = 0; i < n; i++) {
            const float x = (float)pcm[i];
            const float y = a * (y1 + x - x1);
            x1 = x;
            y1 = y;
            /* Gain after the high-pass, never before: the hum that dominated this microphone
             * is exactly what a plain pre-gain would have amplified. */
            int v = (int)(y * SR_POSTGAIN);
            if (v > 32767) {
                v = 32767;
            } else if (v < -32768) {
                v = -32768;
            }
            pcm[i] = (int16_t)v;
        }
        s_hp_x1[pass] = x1;
        s_hp_y1[pass] = y1;
    }
}

/* The filter keeps state between calls, which is right for the live stream and wrong for a
 * one-shot score: without this reset the result of a clip depends on whatever was scored before
 * it (two of five clips came back as 0.00 that way). */
static void sr_highpass_reset(void)
{
    for (int i = 0; i < 2; i++) {
        s_hp_x1[i] = 0.0f;
        s_hp_y1[i] = 0.0f;
    }
}

static void sr_win_alloc(void);
static void sr_win_tick(const int16_t *pcm, int n);

static void sr_listen_forever(void);


/* The wake engine is the one that actually holds the microphone stream, so it is also the
 * honest source for a level reading. Without this, /ctl measured by reading I2S itself and
 * stole a tenth of a second of audio from the decoder on every poll. */
static void sr_level_source(int *rms, int *peak)
{
    if (rms != NULL) {
        *rms = s_sr_level;
    }
    if (peak != NULL) {
        *peak = s_sr_level;
    }
}

/* Register every wake phrase and bind the command list to the model. Kept in one place
 * because the list is owned by the model instance: after a restart that recreates the
 * model, the phrases have to be registered again or the detector knows nothing. */
static int sr_commands_setup(void)
{
if (esp_mn_commands_alloc(s_mn, s_model) != ESP_OK) {
        ESP_LOGE(TAG, "commands alloc failed");
        return -1;
    }
    const bool chinese = (strstr(s_model_name, "cn") != NULL);
    for (size_t i = 0; i < sizeof(WAKE_PHRASES) / sizeof(WAKE_PHRASES[0]); i++) {
        /* The Chinese model takes pinyin syllables as the recognition unit, the English one takes
         * phonemes; registering the wrong kind for the loaded model simply never matches. */
        const esp_err_t err = chinese
            ? esp_mn_commands_add(CMD_WAKE + (int)i, WAKE_PHRASES[i])
            : esp_mn_commands_phoneme_add(CMD_WAKE + (int)i, WAKE_PHRASES[i], WAKE_PHONEMES[i]);
        ESP_LOGI(TAG, "phrase %u '%s' [%s] -> %s", (unsigned)i, WAKE_PHRASES[i],
                 chinese ? "pinyin" : WAKE_PHONEMES[i], err == ESP_OK ? "ok" : esp_err_to_name(err));
    }

    /* What the graph actually holds, and a per-phrase threshold: the phrase threshold is what
     * decides how confident the decoder must be, and the default is tuned for careful
     * speech. Printing the phonemes turns "it does not hear me" into a measurable question. */
    for (int i = 0; i < 12; i++) {
        esp_mn_phrase_t *ph = esp_mn_commands_get_from_index(i);
        if (ph == NULL) {
            break;
        }
        ESP_LOGI(TAG, "phrase[%d] '%s' phonemes '%s' threshold %.2f", i,
                 ph->string ? ph->string : "-", ph->phonemes ? ph->phonemes : "-",
                 (double)ph->threshold);
    }
    /* Fast speech: run together, the four letters are one short word, and the decoder has
     * only a few frames to agree on. These variants give it the same sound with different
     * syllable splits, so a continuous "TGAI" can still land on one of them. They are measured
     * separately through /score and the command ids are above the wake ones on purpose. */
    /* Fast speech: run together, the four letters are one short word. The phoneme spellings that
     * were tried here first ("tiy jhiy ey ay") are not in this model's phone set at all - the
     * board rejected every one with "invalid command, please check format" - so the variants go
     * through the text path instead and let the G2P decide the phones. */
    static const char *const FAST_TEXTS[] = {
        "tee",
        "gee",
        "ay",
        "eye",
    };
    /* The fast-text list is English spelling; the Chinese model rejects every entry ("invalid
     * command"), so it is only used when the English model is the one loaded. */
    for (size_t i = 0; chinese == false && i < sizeof(FAST_TEXTS) / sizeof(FAST_TEXTS[0]); i++) {
        const int id = CMD_WAKE + 20 + (int)i;
        const esp_err_t e = esp_mn_commands_add(id, FAST_TEXTS[i]);
        ESP_LOGI(TAG, "fast '%s' -> %s", FAST_TEXTS[i],
                 e == ESP_OK ? "ok" : esp_err_to_name(e));
    }
    esp_mn_error_t *errors = esp_mn_commands_update();
    if (errors != NULL && errors->num > 0) {
        ESP_LOGW(TAG, "%d phrase(s) rejected by the model", errors->num);
    }
    /* The per-phrase threshold has to be written after the command list is committed: setting
     * it before update() left every phrase at 0.00, and with that the decoder never accepted
     * anything at all (every clip scored 0.000). */
    int tuned = 0;
    for (int i = 0; i < 32; i++) {
        esp_mn_phrase_t *ph = esp_mn_commands_get_from_index(i);
        if (ph == NULL) {
            break;
        }
        ph->threshold = s_det_threshold;
        tuned++;
    }
    ESP_LOGI(TAG, "%d phrase thresholds set to %.2f", tuned, (double)s_det_threshold);
    tg_audio_set_level_source(sr_level_source);
    esp_mn_commands_print();
    sr_win_alloc();
        return 0;
}

static int sr_bring_up(void)
{
    /* The model has to be brought up before it can be used. esp_mn_handle_from_name() with a
     * raw model name is not enough: without esp_srmodel_init() the model list is empty and
     * the lookup falls back to reading /srmodel/<name>/... as files, which is exactly the
     * "Please check if there are target files" message seen on the board. The sequence below
     * is the one the vendor examples use: mount the model partition, filter for a Chinese
     * MultiNet model, and only then ask for its interface. */
    /* The model image is read into external RAM and handed to the loader directly.

     * esp_srmodel_init() maps the partition with esp_partition_mmap() and asks the loader to
     * parse whatever that returned; on this board the mapping does not point at the image
     * (the loader read a model count of -2061352782 from 0x400224a8), so the list came back
     * empty even though the partition itself is correct - reading it back shows the expected
     * header. Copying the partition into PSRAM and calling the loader on that buffer skips
     * the mapping entirely, and keeps the neural model in external memory where this
     * platform wants it. */
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
    if (part == NULL) {
        ESP_LOGE(TAG, "no model partition");
        return -1;
    }
    if (s_model_buf == NULL) {
        ESP_LOGI(TAG, "sr-read: malloc %u bytes from PSRAM", (unsigned)part->size);
        s_model_buf = heap_caps_malloc(part->size, MALLOC_CAP_SPIRAM);
        ESP_LOGI(TAG, "sr-read: malloc -> %p", s_model_buf);
        if (s_model_buf == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the model image (%u bytes)", (unsigned)part->size);
            return -1;
        }
        /* 一次读 3MB 会把 flash 缓存关闭太久，RTC 看门狗（RWDT）直接复位（rst:0x8）。分块读，
         * 每块之间让出 CPU，看门狗就能喂上。 */
        /* 关键：flash 读取期间缓存是关闭的，此时读写 PSRAM 会触发 cache 错误 / 看门狗复位。
         * 因此每块先读进内部 RAM 小缓冲，再 memcpy 到 PSRAM 里的模型镜像。 */
        const size_t chunk = 16 * 1024;
        uint8_t *tmp = (uint8_t *)heap_caps_malloc(chunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (tmp == NULL) {
            ESP_LOGE(TAG, "no internal RAM for the flash staging buffer");
            return -1;
        }
        ESP_LOGI(TAG, "sr-read: start, part=0x%x size=%u buf=%p tmp=%p", (unsigned)part->address,
                 (unsigned)part->size, s_model_buf, tmp);
        size_t off = 0;
        esp_err_t rerr = ESP_OK;
        while (off < part->size) {
            size_t n = part->size - off;
            if (n > chunk) {
                n = chunk;
            }
            rerr = esp_partition_read(part, off, tmp, n);
            if (rerr != ESP_OK) {
                break;
            }
            memcpy((uint8_t *)s_model_buf + off, tmp, n);
            off += n;
            if ((off % (1024 * 1024)) < chunk) {
                ESP_LOGI(TAG, "sr-read: %u KB", (unsigned)(off / 1024));
            }
            esp_task_wdt_reset();
            vTaskDelay(1);
        }
        heap_caps_free(tmp);
        if (rerr != ESP_OK) {
            ESP_LOGE(TAG, "model read failed (%d) at %u/%u", (int)rerr, (unsigned)off,
                     (unsigned)part->size);
            return -1;
        }
        ESP_LOGI(TAG, "model image read in %u KB chunks (internal staging)", (unsigned)(chunk / 1024));

        ESP_LOGI(TAG, "model image in PSRAM: %u bytes, head=%02x %02x %02x %02x",
                 (unsigned)part->size, s_model_buf[0], s_model_buf[1], s_model_buf[2],
                 s_model_buf[3]);
    }
    tg_mem_mark("sr: before model load");
    s_models = srmodel_load(s_model_buf);
    tg_mem_mark("sr: after model load");
    if (s_models == NULL) {
        ESP_LOGE(TAG, "model image did not parse");
        return -1;
    }
    if (s_models != NULL) {
        ESP_LOGW(TAG, "immediate exists(mn7_cn)=%d fst=%d",
                 esp_srmodel_exists(s_models, "mn7_cn"), esp_srmodel_exists(s_models, "fst"));
    }
    /* The Chinese model first. The wearer speaks Chinese and says the four letters as pinyin
     * syllables (ti-ji-ai); the English model turns every spelling of that into the phone string
     * "Tm qm d i" and scores 0.000 on the connected form at any speed. The Chinese model takes
     * pinyin commands directly, which is the format this sound actually has. */
    const char *mn_name = esp_srmodel_filter(s_models, "mn7", "cn");
    if (mn_name == NULL) {
        mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_CHINESE);
    }
    if (mn_name == NULL) {
        mn_name = esp_srmodel_filter(s_models, "mn7", "en");
    }
    if (mn_name == NULL) {
        mn_name = esp_srmodel_filter(s_models, "mn", "en");
    }
    if (mn_name == NULL) {
        mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    }
    if (mn_name == NULL) {
        mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    }
    if (mn_name == NULL) {
        ESP_LOGE(TAG, "no English MultiNet model in the image");
        return -1;
    }
    ESP_LOGI(TAG, "model '%s'", mn_name);
    s_mn = esp_mn_handle_from_name((char *)mn_name);
    if (s_mn == NULL) {
        ESP_LOGE(TAG, "%s not in the model partition", mn_name);
        return -1;
    }
    s_model = s_mn->create((char *)mn_name, 6000);
    snprintf(s_model_name, sizeof(s_model_name), "%s", mn_name);
    if (s_model == NULL) {
        ESP_LOGE(TAG, "create failed (%u bytes PSRAM free)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return -1;
    }
    /* All neural work happens in the external RAM: the model weights are large and PSRAM
     * has room for them, while internal RAM is the scarce resource on this board. */
    /* No switch_loader_mode() call: the whole model image already lives in PSRAM (it was read
     * there before parsing), so asking the loader to move its weights afterwards only made it
     * re-create buffers under a live model - the first detect() then faulted. */
    s_chunk = s_mn->get_samp_chunksize(s_model);
    /* Faster speech gives the decoder fewer frames to agree on, so the decision threshold is
     * lowered from the model default; it stays adjustable at runtime. */
    if (s_mn->set_det_threshold != NULL) {
        s_mn->set_det_threshold(s_model, s_det_threshold);
        ESP_LOGI(TAG, "detection threshold %.2f", (double)s_det_threshold);
    }
    ESP_LOGI(TAG, "%s ready, %d samples per detect, %u PSRAM free", mn_name, s_chunk,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* No esp_mn_commands_free() here: on the first bring-up nothing has been allocated yet,
     * and freeing a never-allocated command list faults (that was the reboot after "mn7_cn
     * ready"). The list is freed only when this function is re-entered with a live one. */
    if (s_dec_lock == NULL) {
        s_dec_lock = xSemaphoreCreateMutex();
    }
        if (sr_commands_setup() != 0) {
        return -1;
    }
s_ready = 1;
    return 0;
}

/* The engine wants a steady stream of small chunks, so it reads the microphone itself
 * instead of being fed by the wake loop. Continuous listening is the whole point of a
 * vendor wake word model; the old one ran once every 1.05 s and could miss the phrase. */
static void sr_listen_task(void *arg)
{
    (void)arg;
    sr_listen_forever();
}

static void sr_listen_forever(void)
{
    /* The local model's probe task shares this microphone. It notices readiness within one
     * loop and stops probing; starting to capture in the same instant left both tasks reading
     * the I2S stream, which faulted the board. The short pause below makes the hand-over
     * orderly. */
    vTaskDelay(pdMS_TO_TICKS(600));
    int idle_retries = 0;
    for (;;) {
        if (s_paused) {
            /* The assistant is recording or speaking; touching I2S here as well would give two
             * readers of one channel, which reboots the board. */
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        /* Collect a whole chunk even when the read comes back short: dropping the partial
         * samples and sleeping 30 ms was turning a slight hiccup into a large hole in what the
         * decoder hears. */
        int got = 0;
        while (got < s_chunk) {
            const int piece = tg_audio_capture(s_pcm + got, s_chunk - got);
            if (piece <= 0) {
                break;
            }
            got += piece;
        }
        if (got == s_chunk) {
            sr_highpass(s_pcm, got);
        }
    if (got < s_chunk) {
        tg_audio_rx_ensure();
        /* If the channel cannot be enabled the handle is stale (a playback or a listening
         * session tore the I2S driver down). Re-opening the audio path is the only way back
         * to a working microphone, and a wake engine without a microphone is worse than a
         * short re-initialisation. */
        if (tg_audio_last_read_error() != 0) {
            if (++s_recoveries >= 3) {
                s_recoveries = 0;
                ESP_LOGW(TAG, "microphone unusable, re-opening the audio path");
                tg_audio_release();
                vTaskDelay(pdMS_TO_TICKS(200));
                if (!tg_audio_init(16000)) {
                    ESP_LOGE(TAG, "audio path did not come back");
                }
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        }
        /* A disabled or starved channel returns immediately; without this pause the loop
         * became a log flood and no audio was ever analysed. */
        if (++idle_retries >= 20) {
            idle_retries = 0;
            ESP_LOGW(TAG, "microphone gave %d of %d samples", got, s_chunk);
        }
        vTaskDelay(pdMS_TO_TICKS(5));
        continue;
    }
    idle_retries = 0;
        if (got <= 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        /* s_probe_n is file scope (s_probe_n) */
    s_sr_chunks++;
    {
        int64_t acc = 0;
        for (int i = 0; i < got; i++) {
            acc += (s_pcm[i] < 0) ? -s_pcm[i] : s_pcm[i];
        }
        s_sr_level = got > 0 ? (int)(acc / got) : 0;
        if (s_sr_level > 200) {
            s_sr_loud++;
        }
    }
    /* The one place that runs the model. tg_sr_restart() refuses to destroy it while this is set,
     * which is what the fixed 60 ms wait was standing in for. */
    s_task_busy = true;
    const int det = tg_sr_feed(s_pcm, got);
    s_task_busy = false;
    if (det > 0) {
            s_pending++;
        }
    }
}

/* Bring the engine up in the background. Loading the model takes seconds and needs a
 * couple of megabytes, and the panel must not wait for it - a failure here has to leave a
 * working device with the local model, not a black screen. */
static void sr_bring_up_task(void *arg)
{
    (void)arg;
    if (sr_bring_up() == 0) {
        ESP_LOGI(TAG, "wake word engine ready");
        s_pending = 0;
        sr_listen_forever();
    } else {
        ESP_LOGE(TAG, "engine unavailable, the local model stays in charge");
    }
    s_bring_up_task = NULL;
    vTaskDelete(NULL);
}

void tg_sr_start(void)
{
    if (s_bring_up_task != NULL || s_ready) {
        return;
    }
    if (xTaskCreateWithCaps(sr_bring_up_task, "tg_sr_up", 16 * 1024, NULL, 3,
                            &s_bring_up_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "could not start the engine task");
        s_bring_up_task = NULL;
    }
}

void tg_sr_start_task(void)
{
    if (!s_ready || s_task != NULL) {
        return;
    }
    if (s_pcm == NULL) {
        s_pcm = s_pcm_buf;
        if (s_pcm == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the detect buffer");
            return;
        }
    }
    if (xTaskCreateWithCaps(sr_listen_task, "tg_sr", 32 * 1024, NULL, 4, &s_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "task start failed");
        s_task = NULL;
    }
}

int tg_sr_take_hit(void)
{
    if (s_pending <= 0) {
        return 0;
    }
    s_pending = 0;
    return 1;
}

/* Sliding-window second opinion.

 * The streaming decoder only ever sees 512 samples at a time. Measured on this board, the same
 * clips that score 0.48-0.58 through /score (whole clip, one shot) land only about half the time
 * through the live loop, so the audio is there and the streaming decode is what loses it.

 * This keeps the last window of microphone audio and, about once a second, decodes that whole
 * window in one go - the same code path as /score, which is what works. The cost is bounded by
 * the window length and by a guard that skips a turn if the previous decode ran long, so the audio
 * task can never fall behind its own stream.
 */
#define SR_WIN_SECONDS   1.5f
#define SR_WIN_SAMPLES   48000      /* 3 s at 16 kHz: the wake word itself is about 1.8 s,
                                     * and a 1.5 s window never held all of it (measured: a 5 s
                                     * capture scored 0.38, while 2 s slices of it scored 0.00) */
#define SR_WIN_HOP       1600000    /* effectively off: the window decode costs more CPU than it
                                     * buys, and the lost audio time compresses the live stream
                                     * (chunks fell from 190 to 171 per 6 s with it on) */

static int16_t *s_win_buf;          /* ring of recent microphone audio */
static int16_t *s_win_lin;          /* contiguous copy handed to the decoder */
static int s_win_cap;
static int s_win_w;
static int s_win_fill;
static int s_win_hop;
static int64_t s_win_last_us;
static volatile int s_win_hits;

static void sr_win_alloc(void)
{
    if (s_win_buf != NULL) {
        return;
    }
    s_win_cap = SR_WIN_SAMPLES;
    s_win_buf = heap_caps_malloc((size_t)s_win_cap * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_win_lin = heap_caps_malloc((size_t)s_win_cap * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (s_win_buf == NULL || s_win_lin == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the second-opinion window");
        s_win_cap = 0;
    }
}

/* Decode one contiguous buffer the way /score does. Caller holds the decoder lock. */
static int sr_decode_once(const int16_t *pcm, int samples, float *best_out)
{
    if (!s_ready || s_mn == NULL || s_model == NULL || pcm == NULL || samples < s_chunk) {
        return 0;
    }
    if (s_mn->clean != NULL) {
        s_mn->clean(s_model);
    }
    float best = 0.0f;
    int detected = 0;
    for (int off = 0; off + s_chunk <= samples; off += s_chunk) {
        s_mn->detect(s_model, (int16_t *)(pcm + off));
        esp_mn_results_t *res = s_mn->get_results(s_model);
        if (res != NULL && res->num > 0) {
            for (int k = 0; k < res->num && k < 5; k++) {
                if (res->prob[k] > best) {
                    best = res->prob[k];
                }
            }
            detected += res->num;
        }
    }
    if (best_out != NULL) {
        *best_out = best;
    }
    return detected;
}

static int sr_win_linearise(int n)
{
    if (n > s_win_fill) {
        n = s_win_fill;
    }
    int start = s_win_w - n;
    while (start < 0) {
        start += s_win_cap;
    }
    const int first = (start + n <= s_win_cap) ? n : (s_win_cap - start);
    memcpy(s_win_lin, s_win_buf + start, (size_t)first * sizeof(int16_t));
    if (first < n) {
        memcpy(s_win_lin + first, s_win_buf, (size_t)(n - first) * sizeof(int16_t));
    }
    return n;
}

/* Called for every chunk that goes to the streaming decoder, with the decoder lock held. */
static void sr_win_tick(const int16_t *pcm, int n)
{
    if (s_win_cap == 0) {
        return;
    }
    for (int i = 0; i < n; i++) {
        s_win_buf[s_win_w++] = pcm[i];
        if (s_win_w >= s_win_cap) {
            s_win_w = 0;
        }
        if (s_win_fill < s_win_cap) {
            s_win_fill++;
        }
    }
    s_win_hop += n;
    if (s_win_hop < SR_WIN_HOP) {
        return;
    }
    s_win_hop = 0;
    /* Guard: if the previous decode took longer than a quarter of a second, skip this turn so the
     * listen loop keeps up with the microphone; the figure decays so it can recover. */
    static int64_t last_cost_us;
    if (last_cost_us > 250000) {
        last_cost_us /= 2;
        return;
    }
    const int64_t t0 = esp_timer_get_time();
    /* The window is decoded with a short run of silence in front. The decoder needs a silence to
     * speech transition to open a phrase; a window that starts in the middle of room rumble never
     * produced one, which is why every window scored 0.00 while the same audio through /score -
     * which starts at the beginning of the clip - scored 0.56. */
    const int lead = 4800;              /* 300 ms at 16 kHz */
    int have = sr_win_linearise(SR_WIN_SAMPLES - lead);
    if (have < (int)s_chunk) {
        return;
    }
    memmove(s_win_lin + lead, s_win_lin, (size_t)have * sizeof(int16_t));
    memset(s_win_lin, 0, (size_t)lead * sizeof(int16_t));
    have += lead;
    float best = 0.0f;
    const int detected = sr_decode_once(s_win_lin, have, &best);
    const int64_t cost = esp_timer_get_time() - t0;
    last_cost_us = cost;
    s_win_last_us = esp_timer_get_time();
    if (detected > 0) {
        s_win_hits++;
        s_hits++;
        s_last_score = (int)(best * 1000.0f);
        ESP_LOGI(TAG, "window hit: prob %d over %d ms of audio (%d us)", (int)(best * 1000.0f),
                 (have * 1000) / 16000, (int)cost);
    } else {
        ESP_LOGI(TAG, "window prob %.2f over %d ms (%d us)", (double)best,
                 (have * 1000) / 16000, (int)cost);
    }
}


/* Copy the most recent window of microphone audio out, for analysis from the console. */
int tg_sr_window_dump(int16_t *dst, int max_samples)
{
    if (dst == NULL || s_win_cap == 0 || max_samples <= 0) {
        return 0;
    }
    int n = s_win_fill;
    if (n > max_samples) {
        n = max_samples;
    }
    if (n > s_win_cap) {
        n = s_win_cap;
    }
    int start = s_win_w - n;
    while (start < 0) {
        start += s_win_cap;
    }
    for (int i = 0; i < n; i++) {
        int idx = start + i;
        if (idx >= s_win_cap) {
            idx -= s_win_cap;
        }
        dst[i] = s_win_buf[idx];
    }
    return n;
}

int tg_sr_window_hits(void)
{
    return s_win_hits;
}

int16_t s_sr_pcm[2048];        /* filled by tg_sr_feed */

/* Feed whatever the audio layer captured; returns the number of accepted phrases. */
int tg_sr_feed(const int16_t *pcm, int n)
{
    if (!s_ready || s_model == NULL || n < s_chunk) {
        return 0;
    }
    if (s_reset_pending) {
        s_reset_pending = 0;
        if (s_mn->clean != NULL) {
            s_mn->clean(s_model);
        }
    }
    int hits = 0;
    const bool locked = (s_dec_lock != NULL) &&
                        (xSemaphoreTake(s_dec_lock, pdMS_TO_TICKS(2000)) == pdTRUE);
    for (int off = 0; off + s_chunk <= n; off += s_chunk) {
        sr_win_tick(pcm + off, s_chunk);
        const esp_mn_state_t st = s_mn->detect(s_model, (int16_t *)(pcm + off));
        if (st == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *res = s_mn->get_results(s_model);
            if (res != NULL && res->num > 0) {
                const int id = res->command_id[0];
                const int idx = id - CMD_WAKE;
                s_last_score = (int)(res->prob[0] * 1000.0f);
                s_last_phrase = (idx >= 0 && idx < (int)(sizeof(WAKE_PHRASES) /
                                                        sizeof(WAKE_PHRASES[0]))) ? idx : 0;
                ESP_LOGI(TAG, "wake phrase %d, prob %d, raw \"%s\"", id, s_last_score,
                         res->string);
                /* Any registered phrase is a complete wake word. The earlier letter-by-letter
                 * sequence experiment is gone: with three alternative pronunciations of the same
                 * word, demanding the phrases in order meant a single utterance could never wake
                 * the device - which is exactly how "it stopped waking" looked. */
                s_pending++;
                s_hits++;
                hits++;
                ESP_LOGW(TAG, "wake accepted");
            }
        } else if (st == ESP_MN_STATE_TIMEOUT) {
            s_mn->clean(s_model);
        }
    }
    if (locked) {
        xSemaphoreGive(s_dec_lock);
    }
    return hits;
}

void tg_sr_status(int *ready, int *hits, int *score1000, int *phrase)
{
    *ready = s_ready;
    *hits = s_hits;
    *score1000 = s_last_score;
    *phrase = s_last_phrase;
}

const char *tg_sr_phrase(int index)
{
    if (index < 0 || index >= (int)(sizeof(WAKE_PHRASES) / sizeof(WAKE_PHRASES[0]))) {
        return "?";
    }
    return WAKE_PHRASES[index];
}

int tg_sr_last_prob(void)
{
    return s_last_prob;
}

void tg_sr_audio_stats(unsigned *chunks, unsigned *loud, int *level)
{
    if (chunks) {
        *chunks = s_sr_chunks;
    }
    if (loud) {
        *loud = s_sr_loud;
    }
    if (level) {
        *level = s_sr_level;
    }
}

void tg_sr_pause(void)
{
    s_paused = 1;
}


/* Brute force restart of the wake engine: destroy the model, put the microphone back to its
 * power-on state, then create the model again. Measured on the board, recognition after an
 * assistant turn was clearly worse than right after boot, and only a full bring-up restored it.
 */

/* Rebuild the command list with a single phoneme variant (or all of them when idx < 0).
 * Phoneme spellings decide what the decoder actually listens for, so this is the knob that
 * matters for fast speech; having it at run time turns a five minute flash cycle into one
 * console call per variant. */
int tg_sr_use_phoneme(int idx)
{
    if (s_mn == NULL || s_model == NULL) {
        return -1;
    }
    if (s_dec_lock != NULL) {
        xSemaphoreTake(s_dec_lock, portMAX_DELAY);
    }
    esp_mn_commands_clear();
    int added = 0;
    for (int i = 0; i < (int)(sizeof(WAKE_PHRASES) / sizeof(WAKE_PHRASES[0])); i++) {
        if (idx >= 0 && i != idx) {
            continue;
        }
        if (esp_mn_commands_phoneme_add(CMD_WAKE + i, WAKE_PHRASES[i], WAKE_PHONEMES[i]) == ESP_OK) {
            added++;
        }
    }
    esp_mn_commands_update();
    for (int i = 0; i < 32; i++) {
        esp_mn_phrase_t *ph = esp_mn_commands_get_from_index(i);
        if (ph == NULL) {
            break;
        }
        ph->threshold = s_det_threshold;
    }
    if (s_mn->clean != NULL) {
        s_mn->clean(s_model);
    }
    s_seq_step = 0;
    if (s_dec_lock != NULL) {
        xSemaphoreGive(s_dec_lock);
    }
    ESP_LOGW(TAG, "phoneme set switched to %d (%d phrase(s))", idx, added);
    return added;
}

/* Suspend: stop using the model and destroy it, keeping it down.
 *
 * Plan A for video: the decoder needs its picture buffers in internal RAM, and the wake engine holds a large
 * internal workspace. Rather than weakening the wake engine permanently, it is torn down while a video frame is
 * decoded and built again afterwards. tg_sr_load() puts it back exactly as it was (same model, same
 * threshold, same phrases).
 *
 * Returns true when the model is really gone, i.e. its memory has been released. */
bool tg_sr_unload(void)
{
    extern bool tg_ai_running(void);
    if (tg_ai_running()) {
        ESP_LOGW(TAG, "suspend refused: a turn is running");
        return false;
    }
    if (s_paused && s_model == NULL) {
        return true;                        /* already down */
    }
    s_paused = 1;
    s_task_idle_ack = false;
    for (int i = 0; i < 100; i++) {
        if (!s_task_busy) {
            s_task_idle_ack = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_task_idle_ack) {
        ESP_LOGW(TAG, "suspend failed: the listen task is still inside the model");
        s_paused = 0;
        return false;
    }
    const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (s_mn != NULL && s_model != NULL && s_mn->destroy != NULL) {
        s_mn->destroy(s_model);
        s_model = NULL;
    }
    if (s_models != NULL) {
        /* The model list itself holds internal buffers: destroying the MultiNet handle released only 6.4 KB,
         * while the engine had taken about a hundred kilobytes. The list is re-parsed from the PSRAM image on
         * load, so releasing it here is safe and cheap. */
        esp_srmodel_deinit(s_models);
        s_models = NULL;
    }
    s_ready = 0;
    ESP_LOGW(TAG, "wake engine suspended: internal %u -> %u (+%u)",
             (unsigned)before, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) - before));
    return s_model == NULL;
}

/* Resume: build the model again, with the same settings as the first time. */
bool tg_sr_load(void)
{
    if (!s_paused || s_model != NULL) {
        s_paused = 0;
        return true;
    }
    if (s_mn == NULL) {
        s_paused = 0;
        return false;
    }
    if (s_models == NULL && s_model_buf != NULL) {
        s_models = srmodel_load(s_model_buf);
        if (s_models == NULL) {
            ESP_LOGE(TAG, "model list did not come back");
            s_paused = 0;
            return false;
        }
    }
    tg_mem_mark("sr: before create");
    s_model = s_mn->create(s_model_name, 3000);
    tg_mem_mark("sr: after create");
    if (s_model == NULL) {
        ESP_LOGE(TAG, "wake engine did not come back");
        s_paused = 0;
        return false;
    }
    if (s_mn->set_det_threshold != NULL) {
        s_mn->set_det_threshold(s_model, s_det_threshold);
    }
    if (s_mn->clean != NULL) {
        s_mn->clean(s_model);
    }
    s_chunk = s_mn->get_samp_chunksize(s_model);
    if (sr_commands_setup() != 0) {
        ESP_LOGE(TAG, "phrases did not come back");
    }
    s_ready = 1;
    s_paused = 0;
    ESP_LOGW(TAG, "wake engine resumed");
    return true;
}

bool tg_sr_unloaded(void)
{
    return s_model == NULL;
}

void tg_sr_restart(void)
{
    /* Refuse while a turn is running: the assistant owns the microphone then, and tearing the
     * audio path down under it is what reset the board. Its own end-of-turn call does the work. */
    extern bool tg_ai_running(void);
    if (tg_ai_running()) {
        ESP_LOGW(TAG, "restart skipped: a turn is still running");
        return;
    }
    const bool was_paused = s_paused;
    s_paused = 1;
    /* Wait until the listen task says it is out of the model, not for a guessed number of milliseconds.
     * Up to a second, then give up and skip the restart rather than free a buffer that is in use. */
    s_task_idle_ack = false;
    for (int i = 0; i < 100; i++) {
        if (!s_task_busy) {
            s_task_idle_ack = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_task_idle_ack) {
        ESP_LOGW(TAG, "restart skipped: the listen task is still inside the model");
        s_paused = was_paused;
        return;
    }
    if (s_mn != NULL && s_model != NULL && s_mn->destroy != NULL) {
        s_mn->destroy(s_model);
        s_model = NULL;
    }
    tg_audio_restart(16000);
    vTaskDelay(pdMS_TO_TICKS(60));
    if (s_mn != NULL && s_model == NULL) {
        s_model = s_mn->create(s_model_name, 3000);
        if (s_model == NULL) {
            ESP_LOGE(TAG, "model did not come back");
        } else if (s_mn->set_det_threshold != NULL) {
            s_mn->set_det_threshold(s_model, s_det_threshold);
        }
        if (s_mn->clean != NULL) {
            s_mn->clean(s_model);
        }
        s_chunk = s_mn->get_samp_chunksize(s_model);
        if (sr_commands_setup() != 0) {
            ESP_LOGE(TAG, "phrases did not come back");
        }
    }
    s_paused = was_paused;
    ESP_LOGW(TAG, "wake engine restarted");
}

void tg_sr_resume(void)
{
    s_reset_pending = 1;   /* the assistant used the microphone in between */
    s_paused = 0;
}

int tg_sr_paused(void)
{
    return s_paused;
}

void tg_sr_set_threshold(float value)
{
    if (value < 0.05f) {
        value = 0.05f;
    }
    if (value > 0.95f) {
        value = 0.95f;
    }
    s_det_threshold = value;
    if (s_mn != NULL && s_model != NULL && s_mn->set_det_threshold != NULL) {
        s_mn->set_det_threshold(s_model, value);
    }
}

float tg_sr_threshold(void)
{
    return s_det_threshold;
}

/* Score an audio buffer without microphone timing: the console records over HTTP, sends the
 * samples back, and this runs the same decoder over them with the same chunking and the same
 * thresholds. That makes a tuning loop possible without flashing, and the numbers it returns
 * are the numbers the live loop would see. */
void tg_sr_set_highpass(float a)
{
    if (a < 0.70f) {
        a = 0.70f;
    }
    if (a > 0.995f) {
        a = 0.995f;
    }
    s_hp_a = a;
    ESP_LOGI(TAG, "high-pass coefficient %.3f", (double)a);
}

float tg_sr_highpass(void)
{
    return s_hp_a;
}

int tg_sr_score(const int16_t *pcm, int samples, float *best_prob, int *hits)
{
    if (best_prob) {
        *best_prob = 0.0f;
    }
    if (hits) {
        *hits = 0;
    }
    if (!s_ready || s_mn == NULL || s_model == NULL || pcm == NULL || samples < s_chunk) {
        return -1;
    }
    /* Serialise with the listen loop instead of flipping a pause flag: two decoder calls at
     * once are what left the engine unresponsive after a second score. */
    if (s_dec_lock != NULL && xSemaphoreTake(s_dec_lock, pdMS_TO_TICKS(3000)) != pdTRUE) {
        return -2;
    }
    /* Start from a clean decoder state: the listen loop has been feeding room audio into the
     * same model, and a clip scored on top of that partial state matched nothing at all
     * (the best synthetic sample went from 0.77 to 0.00 that way). */
    if (s_mn->clean != NULL) {
        s_mn->clean(s_model);
    }
    sr_highpass_reset();
    float best = 0.0f;
    int detected = 0;
    for (int off = 0; off + s_chunk <= samples; off += s_chunk) {
        /* Same high-pass as the live loop, so a measured score means what the wake path sees. */
        sr_highpass((int16_t *)(pcm + off), s_chunk);
        const esp_mn_state_t st = s_mn->detect(s_model, (int16_t *)(pcm + off));
        if (st == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *res = s_mn->get_results(s_model);
            if (res != NULL) {
                for (int k = 0; k < res->num && k < 5; k++) {
                    if (res->prob[k] > best) {
                        best = res->prob[k];
                    }
                }
                detected += res->num;
                ESP_LOGI(TAG, "score: hit %d, prob %.2f, \"%s\"", res->command_id[0],
                         res->num > 0 ? (double)res->prob[0] : 0.0,
                         res->string);
            }
        } else if (st == ESP_MN_STATE_TIMEOUT) {
            s_mn->clean(s_model);
        }
    }
    if (s_dec_lock != NULL) {
        xSemaphoreGive(s_dec_lock);
    }
    if (best_prob) {
        *best_prob = best;
    }
    if (hits) {
        *hits = detected;
    }
    return detected;
}
