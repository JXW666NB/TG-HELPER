/* Wake word "T-G-A-I": log-mel features and a small DS-CNN, computed on the P4.
 *
 * This mirrors tools/eval_kws.py exactly - that file is the reference the training was
 * validated against, so any change here must be checked against it.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"

#include "tg_kws.h"
#include "tg_audio.h"
#include "kws_weights.h"

static const char *TAG = "tg_kws";

#define SR          16000
#define CLIP        32000          /* 2 s */
#define WIN         400            /* 25 ms */
#define HOP         320            /* 20 ms */
#define NFFT        512
#define NMEL        40
#define TG_KWS_RMS_GATE 800   /* room noise 74-161 (run5: 250-590 after a TTS turn),
                               * real speech 900+; the model scores this board's noise 0.005 */
#define FRAMES      100
#define H_IN        100
#define W_IN        40
#define H_POOL      50
#define W_POOL      20

static float *s_mel;               /* FRAMES x NMEL */
static int s_wake_pcm_n;
static volatile int s_wake_pcm_seq;
static float *s_fb;                /* NMEL x (NFFT/2+1) */
static float s_window[WIN];
static int16_t *s_wake_pcm;    /* the last accepted window, for training */
static float s_last_zcr;        /* speech-likeness of the last window */
static float s_last_hf;
static int s_last_reject;
static float s_last_x;           /* high pass history */
static float *s_twiddle;           /* NFFT/2 complex pairs */
static float *s_h1;                /* H_IN x W_IN x 32 */
static float *s_h2;                /* H_IN x W_IN x 64 */
static float *s_h3;                /* H_POOL x W_POOL x 64 */
static float *s_h4;                /* H_POOL x W_POOL x 128 */
static float *s_t32;               /* ping-pong buffer, 32 channels */
static float *s_t64;               /* ping-pong buffer, 64 channels */
static float s_re[NFFT], s_im[NFFT];
static int s_last_cost_ms;
static bool s_ready;
/* The first captures after boot can be garbage while the codec settles; one such window
 * scored 1.00 and woke the assistant straight after power-on. */
static int64_t s_warmup_until_us;
static int64_t s_first_probe_us;

static void *psram(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    return p;
}

static void fft(float *re, float *im)
{
    for (int i = 1, j = 0; i < NFFT; i++) {
        int bit = NFFT >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= NFFT; len <<= 1) {
        const int half = len >> 1;
        const int step = NFFT / len;
        for (int i = 0; i < NFFT; i += len) {
            for (int k = 0; k < half; k++) {
                const float wr = s_twiddle[2 * (k * step)];
                const float wi = s_twiddle[2 * (k * step) + 1];
                const int a = i + k, b = i + k + half;
                const float xr = re[b] * wr - im[b] * wi;
                const float xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr;        im[a] += xi;
            }
        }
    }
}

bool tg_kws_init(void)
{
    if (s_ready) {
        return true;
    }
    s_mel = psram(NMEL * FRAMES * sizeof(float));
    s_fb = psram(NMEL * (NFFT / 2 + 1) * sizeof(float));
    s_twiddle = psram(NFFT * sizeof(float));
    s_h1 = psram((size_t)H_IN * W_IN * 32 * sizeof(float));
    s_h2 = psram((size_t)H_IN * W_IN * 64 * sizeof(float));
    s_h3 = psram((size_t)H_POOL * W_POOL * 64 * sizeof(float));
    s_h4 = psram((size_t)H_POOL * W_POOL * 128 * sizeof(float));
    s_t32 = psram((size_t)H_IN * W_IN * 32 * sizeof(float));
    s_t64 = psram((size_t)H_POOL * W_POOL * 64 * sizeof(float));
    if (!s_mel || !s_fb || !s_twiddle || !s_h1 || !s_h2 || !s_h3 || !s_h4 ||
        !s_t32 || !s_t64) {
        ESP_LOGE(TAG, "out of memory for activations");
        return false;
    }

    for (int i = 0; i < WIN; i++) {
        s_window[i] = 0.54f - 0.46f * cosf(2.0f * (float)M_PI * i / (WIN - 1));
    }
    /* s_twiddle holds NFFT floats: NFFT/2 complex values as interleaved re/im. The loop
     * bounds used to be NFFT, which wrote 2 KB past the end of the buffer and corrupted
     * the header of the next PSRAM heap block - every later allocation then crashed. */
    for (int i = 0; i < NFFT / 2; i++) {
        const float a = -2.0f * (float)M_PI * i / NFFT;
        s_twiddle[2 * i] = cosf(a);
        s_twiddle[2 * i + 1] = sinf(a);
    }

    /* mel filterbank: same triangle construction as the numpy side */
    float low = 2595.0f * log10f(1.0f + 20.0f / 700.0f);
    float high = 2595.0f * log10f(1.0f + (SR / 2.0f) / 700.0f);
    int bins[NMEL + 2];
    for (int m = 0; m < NMEL + 2; m++) {
        const float mel = low + (high - low) * m / (NMEL + 1);
        const float hz = 700.0f * (powf(10.0f, mel / 2595.0f) - 1.0f);
        bins[m] = (int)floorf((NFFT + 1) * hz / SR);
    }
    memset(s_fb, 0, NMEL * (NFFT / 2 + 1) * sizeof(float));
    for (int m = 1; m <= NMEL; m++) {
        const int l = bins[m - 1], c = bins[m], r = bins[m + 1];
        for (int k = l; k < c; k++) {
            s_fb[(m - 1) * (NFFT / 2 + 1) + k] = (float)(k - l) / (float)(c - l > 0 ? c - l : 1);
        }
        for (int k = c; k < r; k++) {
            s_fb[(m - 1) * (NFFT / 2 + 1) + k] = (float)(r - k) / (float)(r - c > 0 ? r - c : 1);
        }
    }

    s_warmup_until_us = esp_timer_get_time() + 15 * 1000 * 1000;
    s_ready = true;
    ESP_LOGI(TAG, "ready (%d frames, %d mel, %d params)",
             FRAMES, NMEL, (int)(32 * 1 * 9 + 32 * 9 + 64 * 32 + 64 * 9 + 128 * 64 + 2 * 128));
    return true;
}

/* frames -> log-mel, then per-clip standardisation */
static void features(const int16_t *pcm, int samples)
{
    int frames = 1 + (samples - WIN) / HOP;
    if (frames > FRAMES) {
        frames = FRAMES;
    }
    for (int f = 0; f < FRAMES; f++) {
        const int start = (f < frames ? f : frames - 1) * HOP;
        for (int i = 0; i < WIN; i++) {
            s_re[i] = (float)pcm[start + i] / 32768.0f * s_window[i];
            s_im[i] = 0;
        }
        for (int i = WIN; i < NFFT; i++) {
            s_re[i] = 0;
            s_im[i] = 0;
        }
        fft(s_re, s_im);
        for (int m = 0; m < NMEL; m++) {
            float acc = 0;
            for (int k = 0; k <= NFFT / 2; k++) {
                const float p = s_re[k] * s_re[k] + s_im[k] * s_im[k];
                acc += p * s_fb[m * (NFFT / 2 + 1) + k];
            }
            s_mel[f * NMEL + m] = logf(acc + 1e-6f);
        }
    }
    float sum = 0, sumsq = 0;
    const int n = FRAMES * NMEL;
    for (int i = 0; i < n; i++) {
        sum += s_mel[i];
        sumsq += s_mel[i] * s_mel[i];
    }
    const float mean = sum / n;
    const float var = sumsq / n - mean * mean;
    const float std = sqrtf(var > 0 ? var : 1e-6f);
    for (int i = 0; i < n; i++) {
        s_mel[i] = (s_mel[i] - mean) / std;
    }
}

static inline float clamp0(float v)
{
    return v > 0 ? v : 0;
}

float tg_kws_score(const int16_t *pcm, int samples)
{
    if (!s_ready && !tg_kws_init()) {
        return -1.0f;
    }
    const int64_t t0 = esp_timer_get_time();
    features(pcm, samples);

    /* c1: 3x3, 1 -> 32, pad 1 */
    for (int y = 0; y < H_IN; y++) {
        for (int x = 0; x < W_IN; x++) {
            for (int c = 0; c < 32; c++) {
                float acc = kws_c1_1[c];
                for (int ky = 0; ky < 3; ky++) {
                    const int yy = y + ky - 1;
                    if (yy < 0 || yy >= H_IN) {
                        continue;
                    }
                    for (int kx = 0; kx < 3; kx++) {
                        const int xx = x + kx - 1;
                        if (xx < 0 || xx >= W_IN) {
                            continue;
                        }
                        acc += s_mel[yy * W_IN + xx] * kws_c1_0[c * 9 + ky * 3 + kx];
                    }
                }
                s_h1[(y * W_IN + x) * 32 + c] = clamp0(acc);
            }
        }
    }

    /* d1: depthwise 3x3 over 32 channels */
    for (int y = 0; y < H_IN; y++) {
        for (int x = 0; x < W_IN; x++) {
            for (int c = 0; c < 32; c++) {
                float acc = kws_d1_1[c];
                for (int ky = 0; ky < 3; ky++) {
                    const int yy = y + ky - 1;
                    if (yy < 0 || yy >= H_IN) {
                        continue;
                    }
                    for (int kx = 0; kx < 3; kx++) {
                        const int xx = x + kx - 1;
                        if (xx < 0 || xx >= W_IN) {
                            continue;
                        }
                        acc += s_h1[(yy * W_IN + xx) * 32 + c] * kws_d1_0[c * 9 + ky * 3 + kx];
                    }
                }
                s_t32[(y * W_IN + x) * 32 + c] = clamp0(acc);
            }
        }
    }
    { float *tmp = s_h1; s_h1 = s_t32; s_t32 = tmp; }

    /* p1: 1x1, 32 -> 64 */
    for (int p = 0; p < H_IN * W_IN; p++) {
        const float *src = &s_h1[p * 32];
        for (int c = 0; c < 64; c++) {
            float acc = kws_p1_1[c];
            const float *w = &kws_p1_0[c * 32];
            for (int k = 0; k < 32; k++) {
                acc += src[k] * w[k];
            }
            s_h2[p * 64 + c] = clamp0(acc);
        }
    }

    /* 2x2 average pool -> 50 x 20 */
    for (int y = 0; y < H_POOL; y++) {
        for (int x = 0; x < W_POOL; x++) {
            for (int c = 0; c < 64; c++) {
                float acc = 0;
                for (int dy = 0; dy < 2; dy++) {
                    for (int dx = 0; dx < 2; dx++) {
                        acc += s_h2[((y * 2 + dy) * W_IN + (x * 2 + dx)) * 64 + c];
                    }
                }
                s_h3[(y * W_POOL + x) * 64 + c] = acc * 0.25f;
            }
        }
    }

    /* c2: depthwise 3x3 over 64 channels (in place on h3) */
    for (int y = 0; y < H_POOL; y++) {
        for (int x = 0; x < W_POOL; x++) {
            for (int c = 0; c < 64; c++) {
                float acc = kws_c2_1[c];
                for (int ky = 0; ky < 3; ky++) {
                    const int yy = y + ky - 1;
                    if (yy < 0 || yy >= H_POOL) {
                        continue;
                    }
                    for (int kx = 0; kx < 3; kx++) {
                        const int xx = x + kx - 1;
                        if (xx < 0 || xx >= W_POOL) {
                            continue;
                        }
                        acc += s_h3[(yy * W_POOL + xx) * 64 + c] * kws_c2_0[c * 9 + ky * 3 + kx];
                    }
                }
                s_t64[(y * W_POOL + x) * 64 + c] = clamp0(acc);
            }
        }
    }
    { float *tmp = s_h3; s_h3 = s_t64; s_t64 = tmp; }

    /* p2: 1x1, 64 -> 128 */
    for (int p = 0; p < H_POOL * W_POOL; p++) {
        const float *src = &s_h3[p * 64];
        for (int c = 0; c < 128; c++) {
            float acc = kws_p2_1[c];
            const float *w = &kws_p2_0[c * 64];
            for (int k = 0; k < 64; k++) {
                acc += src[k] * w[k];
            }
            s_h4[p * 128 + c] = clamp0(acc);
        }
    }

    /* global average pool -> 128 */
    float pooled[128];
    for (int c = 0; c < 128; c++) {
        pooled[c] = 0;
    }
    for (int p = 0; p < H_POOL * W_POOL; p++) {
        for (int c = 0; c < 128; c++) {
            pooled[c] += s_h4[p * 128 + c];
        }
    }
    const float inv = 1.0f / (float)(H_POOL * W_POOL);
    for (int c = 0; c < 128; c++) {
        pooled[c] *= inv;
    }

    /* fc -> 2 logits -> softmax */
    float logits[2];
    for (int o = 0; o < 2; o++) {
        float acc = kws_fc_1[o];
        const float *w = &kws_fc_0[o * 128];
        for (int k = 0; k < 128; k++) {
            acc += pooled[k] * w[k];
        }
        logits[o] = acc;
    }
    const float m = logits[0] > logits[1] ? logits[0] : logits[1];
    const float e0 = expf(logits[0] - m);
    const float e1 = expf(logits[1] - m);
    s_last_cost_ms = (int)((esp_timer_get_time() - t0) / 1000);
    return e1 / (e0 + e1);
}

/* One gated probe: record 2 s, skip the model unless the level says somebody is
 * talking, then score. In a quiet room this costs a recording and nothing else,
 * which is what makes a 500 ms model usable on a wearable. */
/* Allocate everything at boot: allocating 3 MB in the middle of a probe races the
 * container's own allocations and made heap corruption more likely. */
bool tg_kws_preinit(void)
{
    return tg_kws_init();
}

/* Learned room level. The microphone sits at the ear, so ordinary speech arrives only a
 * little above the room; a fixed gate either missed the wearer or fired on noise. The
 * floor follows quiet windows and the gate sits just above it. */
static int s_floor_rms = 200;
static bool s_win_primed;   /* the sliding window has its history */

/* Capture exactly what the wake probe would analyse, for collecting training data from
 * this board's own microphone. Returns the number of samples. */
int tg_kws_capture(int16_t *dst, int max_samples)
{
    if (dst == NULL || max_samples <= 0) {
        return 0;
    }
    tg_audio_lock();
    int got = 0;
    if (tg_audio_init(16000)) {
        got = tg_audio_capture(dst, max_samples);
        if (got < 0) {
            got = 0;
        }
    }
    tg_audio_unlock();
    return got;
}

/* Hand out the last plausible window for training. */
const int16_t *tg_kws_last_window(int *n, int *seq)
{
    *n = s_wake_pcm_n;
    *seq = s_wake_pcm_seq;
    return s_wake_pcm;
}

int tg_kws_floor(void)
{
    return s_floor_rms;
}

int tg_kws_probe(float *score, int *rms_out)
{
    static int16_t *pcm;
    tg_audio_lock();
    *score = 0;
    *rms_out = 0;
    if (pcm == NULL) {
        pcm = heap_caps_malloc(32000 * sizeof(int16_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (pcm == NULL) {
            tg_audio_unlock();
            return -1;
        }
    }
    if (!tg_audio_init(16000)) {
        tg_audio_unlock();
        return -1;
    }
    /* Sliding window: keep the second half of the previous window and capture only the
     * new second. Consecutive windows then overlap by half, so a 1.5 s phrase is seen by
     * two of them - the probe cycle used to be 2.8 s, longer than the phrase, and the
     * "two windows agree" rule could never be satisfied.
     */
    const int half = 16000;
    if (!s_win_primed) {
        const int got0 = tg_audio_capture(pcm, 32000);
        if (got0 < 400) {
            tg_audio_unlock();
            return -2;
        }
        s_win_primed = true;
    } else {
        memmove(pcm, pcm + half, (size_t)(32000 - half) * sizeof(int16_t));
        const int got1 = tg_audio_capture(pcm + (32000 - half), half);
        if (got1 < 400) {
            tg_audio_unlock();
            return -2;
        }
    }
    const int got = 32000;
    double acc = 0;
    for (int i = 0; i < got; i++) {
        acc += (double)pcm[i] * pcm[i];
    }
    const int rms = (int)sqrt(acc / got);
    *rms_out = rms;

    /* Speech-likeness of the window. A wake word model of this size cannot tell a spoken
     * phrase from a door slam; two cheap statistics can: speech has a moderate zero crossing
     * rate and little energy above 3 kHz, while hiss and impacts do not. The reference
     * implementation on this chip class (Espressif AFE, what the open source assistants use)
     * solves this with a full front end; this is the approximation that fits here. */
    int zc = 0;
    for (int i = 1; i < got; i++) {
        if ((pcm[i - 1] < 0) != (pcm[i] < 0)) {
            zc++;
        }
    }
    const float zcr = got > 1 ? (float)zc / (float)(got - 1) : 0.0f;

    /* one-pole high pass at about 3 kHz, then compare energies */
    static float hp_y1;
    double e_all = 0.0, e_hf = 0.0;
    const float a = 0.75f;                     /* 16 kHz: cutoff near 3 kHz */
    for (int i = 0; i < got; i++) {
        const float x = (float)pcm[i];
        hp_y1 = a * (hp_y1 + x - s_last_x);
        s_last_x = x;
        const double v = (double)pcm[i];
        e_all += v * v;
        const double h = (double)hp_y1;
        e_hf += h * h;
    }
    const float hf_ratio = e_all > 1.0 ? (float)(e_hf / e_all) : 1.0f;
    s_last_zcr = zcr;
    s_last_hf = hf_ratio;

    /* reject obvious non-speech before the model is even asked */
    if (zcr < 0.01f || zcr > 0.35f || hf_ratio > 0.75f) {
        s_last_reject = 1;
        tg_audio_unlock();
        return 0;
    }
    s_last_reject = 0;
    if (s_first_probe_us == 0) {
        s_first_probe_us = esp_timer_get_time();
    }
    if (esp_timer_get_time() - s_first_probe_us < 15 * 1000 * 1000) {
        tg_audio_unlock();
        return 0;                    /* warm-up: ignore the microphone for 15 s */
    }
    if (rms > 24000) {
        tg_audio_unlock();
        return 0;                    /* clipping or a handling thump, not speech */
    }
    /* follow the floor: quiet windows pull it down, loud ones leave it alone */
    if (rms < s_floor_rms * 2) {
        s_floor_rms = (s_floor_rms * 7 + rms) / 8;
    }
    if (s_floor_rms < 120) {
        s_floor_rms = 120;
    } else if (s_floor_rms > 900) {
        s_floor_rms = 900;
    }
    /* A smaller margin over the floor: at the ear the wearer's voice arrives only a few
     * times louder than the room, and a gate that is too high skips the probe entirely -
     * the model never runs, so the phrase cannot be recognised at all. */
    const int gate = s_floor_rms * 6 / 5 + 100 < 220 ? 220 : s_floor_rms * 6 / 5 + 100;
    if (rms < gate) {
        tg_audio_unlock();
        return 0;                    /* quiet: do not spend 500 ms on the model */
    }
    *score = tg_kws_score(pcm, got);
    /* Keep the audio of any window the model finds plausible. These are exactly the
     * recordings needed to retrain the negatives: the console can fetch them with
     * /wakeaudio and the training pipeline can then learn what to reject. */
    if (*score >= 0.55f) {
        if (s_wake_pcm == NULL) {
            s_wake_pcm = heap_caps_malloc(32000 * sizeof(int16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (s_wake_pcm != NULL) {
            memcpy(s_wake_pcm, pcm, (size_t)got * sizeof(int16_t));
            s_wake_pcm_n = got;
            s_wake_pcm_seq++;
        }
    }
    tg_audio_unlock();
    return 1;
}

int tg_kws_last_cost_ms(void)
{
    return s_last_cost_ms;
}
