/* Audio for the TGOS glasses: ES8311 codec + I2S, mic in and speaker out.
 *
 * The codec driver is Espressif's esp_codec_dev (vendored, not retyped): it holds the
 * ES8311 register programme for each sample rate, which is the part that is easy to
 * get subtly wrong by hand.
 */

#include "../tg_devmgr/tg_devmgr.h"
#include "../tg_mem/tg_mem.h"
#include "../tg_mem/tg_mem.h"
#include "../tg_mem/tg_mem.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"

#include "tg_audio.h"
#include "tg_devmgr.h"
#include "tg_audio_out.h"
#include "tg_input.h"

static const char *TAG = "tg_audio";

static void lock_audio(void);
static void unlock_audio(void);

#define TG_I2S_MCLK 13
#define TG_I2S_BCLK 12
#define TG_I2S_WS   10
#define TG_I2S_DOUT 9
#define TG_I2S_DIN  11
#define TG_AMP_GPIO 53

static void audio_hub_start(void);
static void audio_hub_stop(void);

/* The hub is the only reader of the microphone, so what it receives is the only honest
 * level: measuring by reading I2S used to steal samples from the wake engine. */
/* Optional hook: the wake engine reports the level of the audio it is actually
 * processing, so that measuring never has to read the I2S channel.
 */
static void (*s_level_source)(int *rms, int *peak);
static volatile int s_hub_rms;
static volatile int s_hub_peak;
static volatile int64_t s_hub_peak_us;
static TaskHandle_t s_hub_task;

static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx;
/* Whether this module enabled the RX channel. "already enabled or not initialized" is one
 * error code for two opposite states; treating an enabled channel as broken made rx_ensure
 * disable the channel the hub was reading, every 32 ms, forever. */
static volatile bool s_rx_on;
static esp_codec_dev_handle_t s_dev;
static float s_in_gain_db = 18.0f;   /* microphone gain; 36 dB clipped the ADC */
static int s_rate;
static int s_last_read_err;
static int s_volume = 100;  /* 默认音量 100（用户要求）。tts_shape 仍把峰值压到半幅，限幅生效；
                             * 若高音量下出现掉电重启，可在此回退或改小 */

/* The amplifier pin stays powered unless something turns it off, and with it on the
 * codec's own noise floor plus I2S underrun hiss is heard as a "snowy TV" after every
 * reply. Mute and cut the amplifier 1.5 s after the last write. */
static void audio_touch(void)
{
    if (s_dev != NULL) {
        esp_codec_dev_set_out_mute(s_dev, false);
    }
    gpio_set_level(TG_AMP_GPIO, 1);
}
/* Two tasks can want the codec at once (the wake word probe and an HTTP audio call).
 * Without this they deadlock inside the codec/I2C driver. */
static SemaphoreHandle_t s_lock;

static bool tg_audio_init_locked(int rate);

static void lock_audio(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateRecursiveMutex();
    }
    if (s_lock != NULL) {
        xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    }
}

static void unlock_audio(void)
{
    if (s_lock != NULL) {
        xSemaphoreGiveRecursive(s_lock);
    }
}

/* Taken by anything that drives the codec for a whole operation (a probe, an HTTP
 * audio call) so two tasks cannot interleave inside the driver. Recursive, so the
 * public functions below can lock again safely. */
void tg_audio_lock(void)
{
    lock_audio();
}

void tg_audio_unlock(void)
{
    unlock_audio();
}

static bool amp_on(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << TG_AMP_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&io) != ESP_OK) {
        return false;
    }
    return gpio_set_level(TG_AMP_GPIO, 1) == ESP_OK;
}

static bool i2s_bringup(int rate)
{
    if (s_tx != NULL) {
        return true;
    }
    i2s_chan_config_t chan = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        /* 240 frames is only 60 ms at 24 kHz, less than one write in tg_audio_play:
         * every write then starved the DMA and the TTS came out raspy. */
        /* The pair is full duplex and shares this DMA configuration, so every descriptor here is paid twice:
         * 16 x 512 frames is 32 KB per direction, 64 KB of internal DMA in total. That is what starved the SD
         * card (sdmmc_allocate_aligned_buf: not enough mem) and the hosted transport
         * ("failed to allocate buffer for slot 0 in double_buf") at boot. Ten descriptors still hold 320 ms at
         * 16 kHz - the failure that mattered was at 192 ms - and return 24 KB to the rest of the system. */
        .dma_desc_num = 10,
        .dma_frame_num = 512,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = true,
        .allow_pd = false,
    };
    if (i2s_new_channel(&chan, &s_tx, &s_rx) != ESP_OK) {
        ESP_LOGE(TAG, "i2s channel failed");
        return false;
    }

    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        /* the codec's I2S slots are stereo; mono conversion happens in software so
         * the codec and the I2S peripheral agree on the frame layout */
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = TG_I2S_MCLK,
            .bclk = TG_I2S_BCLK,
            .ws = TG_I2S_WS,
            .dout = TG_I2S_DOUT,
            .din = TG_I2S_DIN,
            .invert_flags = { false, false, false },
        },
    };
    std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    if (i2s_channel_init_std_mode(s_tx, &std) != ESP_OK ||
        i2s_channel_init_std_mode(s_rx, &std) != ESP_OK) {
        ESP_LOGE(TAG, "i2s std mode failed");
        return false;
    }
    if (i2s_channel_enable(s_tx) != ESP_OK || i2s_channel_enable(s_rx) != ESP_OK) {
        s_rx_on = false;
        ESP_LOGE(TAG, "i2s enable failed");
        return false;
    }
    s_rx_on = true;        /* ours, and running */
    /* Start the hub before returning. It used to sit after the return, which made it dead code:
     * the single reader never ran, capture fell back to reading the receive channel itself, found it
     * empty, cycled it, and the log filled with "i2s_channel_enable: the channel has already enabled
     * or not initialized" every 32 ms - the wake word heard nothing and an application's sound never
     * started. */
    audio_hub_start();
    return true;
}


/* Force the whole audio path back to its power-on state: close the codec, disable both I2S
 * channels, then bring everything up again from scratch. The assistant uses this after a turn,
 * because the microphone and the wake engine are measurably worse afterwards and a fresh
 * bring-up is the only thing that reliably restores them. */
bool tg_audio_restart(int rate)
{
    lock_audio();
    if (s_dev != NULL) {
        esp_codec_dev_close(s_dev);
        esp_codec_dev_delete(s_dev);
        s_dev = NULL;
    }
    if (s_tx != NULL) {
        i2s_channel_disable(s_tx);
    }
    if (s_rx != NULL) {
        i2s_channel_disable(s_rx);
    }
    if (s_tx != NULL) {
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_rx != NULL) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    s_rate = 0;
    unlock_audio();
    const bool ok = tg_audio_init(rate > 0 ? rate : 16000);
    ESP_LOGW(TAG, "audio path restarted (%s)", ok ? "ok" : "failed");
    return ok;
}


/* ---- 麦克风作为受仲裁的资源 ------------------------------------------------------------
 *
 * 参数用 int*（采样率）。up() 做两件事：把音频通路切到该速率、确保采集通道开着。之前这些是靠
 * shell 里手工 pause/resume 加上"重建一次"来维持，应用改过速率后就没人负责还原，于是助手的 ASR
 * 在应用之后取不到音频、一路等到超时。
 */
static int mic_dev_up(const void *arg)
{
    int rate = 16000;
    if (arg != NULL) {
        int want = *(const int *)arg;
        if (want >= 8000 && want <= 48000) {
            rate = want;
        }
    }
    /* Reconfiguring the codec is not free: the I2S channels are disabled and re-enabled inside, so the
     * output manager must not be writing at that moment. The audio lock is recursive, so nesting is fine. */
    tg_audio_lock();
    if (tg_audio_rate() != rate) {
        tg_audio_set_rate(rate);
        ESP_LOGI("tg_audio", "microphone claim switched the codec to %d Hz", rate);
    }
    tg_audio_rx_ensure();
    const int ok = tg_audio_hub_running() ? 0 : -1;
    tg_audio_unlock();
    return ok;
}

static void mic_dev_down(void)
{
    /* 不做硬件动作：停止采集由持有方自己决定，这里只表示"没人再声明需要它"。 */
}

/* Audio output. Unlike the microphone there is one player at a time by design, so the registry is what makes
 * "whoever wants the speaker must ask" true instead of a comment. up() brings the I2S pair up on first use. */
static int spk_up(const void *arg)
{
    (void)arg;
    return i2s_bringup(16000) ? 0 : -1;
}

static const tg_dev_desc_t s_spk_desc = {
    .name = "spk",
    .priority = 1,
    .always_on = false,
    .ops = { .up = spk_up, .down = NULL },
};
static const tg_dev_desc_t s_mic_desc = {
    .name = "mic",
    .priority = 1,
    /* Not always_on any more. The capture hub holds it at TG_DEV_PRIO_WAKE for as long as it runs, a recording or
     * an assistant turn takes it at a higher priority, and an application that wants the microphone has to ask.
     * Before this the microphone was declared permanently available, so nothing could tell who was actually
     * listening and two applications could capture at once. */
    .always_on = false,
    .ops = { .up = mic_dev_up, .down = mic_dev_down },
};

static void mic_dev_register_once(void)
{
    static bool done;
    if (!done) {
        done = true;
        tg_dev_register(&s_mic_desc);
    tg_dev_register(&s_spk_desc);
    }
}

bool tg_audio_init(int rate)
{
    mic_dev_register_once();

    lock_audio();
    const bool r = tg_audio_init_locked(rate);
    unlock_audio();
    return r;
}

static bool tg_audio_init_locked(int rate)
{
    if (rate <= 0) {
        rate = 16000;
    }
    if (s_dev != NULL) {
        return tg_audio_set_rate(rate);
    }
    if (!i2s_bringup(rate)) {
        return false;
    }
    if (!amp_on()) {
        ESP_LOGW(TAG, "amplifier enable failed");
    }

    i2c_master_bus_handle_t bus = tg_input_i2c_bus();
    if (bus == NULL) {
        ESP_LOGE(TAG, "no i2c bus for the codec");
        return false;
    }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bus,
    };
    const audio_codec_ctrl_if_t *ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl == NULL) {
        ESP_LOGE(TAG, "codec control interface failed");
        return false;
    }

    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&(audio_codec_i2s_cfg_t){
        .port = I2S_NUM_0,
        .tx_handle = s_tx,
        .rx_handle = s_rx,
    });
    if (data == NULL) {
        ESP_LOGE(TAG, "codec data interface failed");
        return false;
    }

    es8311_codec_cfg_t es = {
        .ctrl_if = ctrl,
        .gpio_if = NULL,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = -1,               /* the amplifier pin is driven by amp_on() */
        .master_mode = false,       /* the ESP32-P4 is the I2S master */
        .use_mclk = true,
        .invert_mclk = false,
        .invert_sclk = false,
        .no_dac_ref = false,
        .mclk_div = 256,
    };
    const audio_codec_if_t *codec = es8311_codec_new(&es);
    if (codec == NULL) {
        ESP_LOGE(TAG, "es8311 init failed");
        return false;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .codec_if = codec,
        .data_if = data,
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
    };
    s_dev = esp_codec_dev_new(&dev_cfg);
    if (s_dev == NULL) {
        ESP_LOGE(TAG, "codec device failed");
        return false;
    }
    s_rate = rate;
    tg_ao_set_hw_rate(rate);      /* the mixer resamples against the real device rate */
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,          /* the codec's I2S slots are stereo even for one mic */
        .sample_rate = rate,
    };
    const int ret = esp_codec_dev_open(s_dev, &fs);
    if (ret != 0) {
        ESP_LOGE(TAG, "codec open failed (%d)", ret);
        s_dev = NULL;
        return false;
    }
    /* s_volume, not a fixed 75: the turn-end restart goes through this path, and a hard coded
     * 75 pushed the speaker back to a level that browns the board out on the next answer. */
    esp_codec_dev_set_out_vol(s_dev, s_volume);
    /* a wearable mic is quiet at arm's length: lift the input so room noise is
     * visible in the level readings, and make sure it is not muted */
    esp_codec_dev_set_in_gain(s_dev, s_in_gain_db);
    /* 42 dB measured better live than 24 dB (three wakes in five against two in five through the
     * speaker at this distance) and the captured peak stays near 21000, so no clipping. */
    esp_codec_dev_write_reg(s_dev, 0x16, 7);
    esp_codec_dev_set_in_mute(s_dev, false);
    esp_codec_dev_set_out_mute(s_dev, false);
    float gain = 0;
    bool muted = true;
    esp_codec_dev_get_in_gain(s_dev, &gain);
    esp_codec_dev_get_in_mute(s_dev, &muted);
    tg_mem_mark("audio: ready");
    ESP_LOGI(TAG, "ready (%d Hz, mic gain %.1f dB, muted %d)", rate, gain, (int)muted);
    return true;
}

static bool tg_audio_set_rate_locked(int rate);

/* Public entry: always under the audio lock. Reconfiguring the I2S clock while the mixer task is inside
 * i2s_channel_write is what took the board down when the assistant claimed the microphone. */
bool tg_audio_set_rate(int rate)
{
    lock_audio();
    const bool r = tg_audio_set_rate_locked(rate);
    unlock_audio();
    return r;
}

static bool tg_audio_set_rate_locked(int rate)
{
    if (s_dev == NULL) {
        return tg_audio_init_locked(rate);
    }
    if (rate == s_rate) {
        return true;
    }
    /* The I2S clocks have to follow too: the codec alone reopening at 24 kHz while the
     * peripheral still runs at 16 kHz plays the audio at the wrong speed, which is heard
     * as noise. */
    i2s_channel_disable(s_tx);
    i2s_channel_disable(s_rx);
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    clk.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    i2s_channel_reconfig_std_clock(s_tx, &clk);
    i2s_channel_reconfig_std_clock(s_rx, &clk);
    i2s_channel_enable(s_tx);
    if (i2s_channel_enable(s_rx) == ESP_OK) {
        s_rx_on = true;
    } else {
        s_rx_on = false;
    }

    esp_codec_dev_close(s_dev);
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .sample_rate = rate,
    };
    if (esp_codec_dev_open(s_dev, &fs) != 0) {
        ESP_LOGE(TAG, "rate change to %d failed", rate);
        return false;
    }
    /* Reopening the codec resets the mixer: without these the TTS audio at 24 kHz was
     * written successfully but came out silent. */
    esp_codec_dev_set_out_vol(s_dev, s_volume);
    esp_codec_dev_set_out_mute(s_dev, false);
    esp_codec_dev_set_in_gain(s_dev, s_in_gain_db);
    esp_codec_dev_set_in_mute(s_dev, false);
    s_rate = rate;
    tg_ao_set_hw_rate(rate);      /* the mixer resamples against the real device rate */
    ESP_LOGI(TAG, "rate -> %d Hz", rate);
    return true;
}

void tg_audio_level(int ms, int *rms, int *peak)
{
    if (s_rx != NULL && s_hub_task == NULL && s_level_source != NULL) {
        int r = 0, p = 0;
        s_level_source(&r, &p);
        if (rms != NULL) {
            *rms = r;
        }
        if (peak != NULL) {
            *peak = p;
        }
        (void)ms;
        return;
    }
    if (s_rx != NULL && s_hub_task != NULL) {
        if (rms != NULL) {
            *rms = s_hub_rms;
        }
        if (peak != NULL) {
            const int64_t age = esp_timer_get_time() - s_hub_peak_us;
            *peak = (age < 500000) ? s_hub_peak : 0;
        }
        (void)ms;
        return;
    }
    *rms = 0;
    *peak = 0;
    if (s_rx == NULL || ms <= 0) {
        return;
    }
    /* The codec helper's read path returns nothing on this board even though the I2S
     * bus carries microphone data (measured: raw rms 66, peak 386 from room noise
     * while esp_codec_dev_read returned 0), so capture reads the peripheral. */
    EXT_RAM_BSS_ATTR static int16_t buf[2048];
    const int want = (s_rate / 1000) * 10 * 2 * (int)sizeof(int16_t);
    double acc = 0;
    int n = 0;
    int pk = 0;
    for (int block = 0; block < ms / 10; block++) {
        size_t got = 0;
        const esp_err_t err = i2s_channel_read(s_rx, buf,
                                               want > (int)sizeof(buf) ? (int)sizeof(buf) : want,
                                               &got, pdMS_TO_TICKS(60));
        if (err != ESP_OK || got == 0) {
            s_last_read_err = (got == 0) ? -1 : (int)err;
            break;
        }
        s_last_read_err = 0;
        const int cnt = got / (int)sizeof(int16_t);
        for (int i = 0; i + 1 < cnt; i += 2) {   /* left slot carries the microphone */
            const int v = buf[i];
            acc += (double)v * v;
            if (abs(v) > pk) {
                pk = abs(v);
            }
        }
        n += cnt / 2;
    }
    if (n > 0) {
        *rms = (int)sqrt(acc / n);
    }
    *peak = pk;
}

static void audio_touch(void);


/* Peak limiting with make-up gain, applied to everything that goes to the speaker.
 * The supply on this board sags on transients - a spoken word at volume 75 reset the whole
 * device - but speech is mostly crest factor. Cutting the peaks to about half scale and lifting
 * the rest makes it louder on average while drawing less current. */
static void tts_shape(int16_t *pcm, int n)
{
    int peak = 0;
    for (int i = 0; i < n; i++) {
        const int v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (v > peak) {
            peak = v;
        }
    }
    if (peak < 8) {
        return;                       /* silence: nothing to scale */
    }
    const int target = 15000;         /* a little under half scale */
    float g = (float)target / (float)peak;
    if (g > 3.2f) {
        g = 3.2f;                     /* at most +10 dB of make-up */
    }
    for (int i = 0; i < n; i++) {
        int v = (int)((float)pcm[i] * g);
        if (v > target) {
            v = target;
        } else if (v < -target) {
            v = -target;
        }
        pcm[i] = (int16_t)v;
    }
}


/* 0..100, applied to the codec. Used by the shell's volume overlay and by the assistant's
 * volume tool, so both paths agree on where the level lives. */
void tg_audio_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    lock_audio();
    s_volume = volume;
    if (s_dev != NULL) {
        esp_codec_dev_set_out_vol(s_dev, s_volume);
    }
    unlock_audio();
}

int tg_audio_volume(void)
{
    return s_volume;
}


/* ---- the three calls the output manager needs ------------------------------------------------
 *
 * The manager owns scheduling and buffering; these keep the hardware knowledge here, where the
 * codec handle and the I2S channel live. Every sound in the system ends up in ao_hw_write, which is
 * the point: one place applies the volume and the limiter, one place knows the current rate.
 */
static int ao_hw_open(int rate)
{
    if (!tg_audio_init(rate)) {
        return -1;
    }
    return 0;
}

static int ao_hw_write(const int16_t *pcm, int samples)
{
    if (s_dev == NULL || pcm == NULL || samples <= 0) {
        return 0;
    }
    EXT_RAM_BSS_ATTR static int16_t stereo[1024];
    lock_audio();
    audio_touch();
    int done = 0;
    while (done < samples) {
        int n = samples - done;
        if (n > 512) {
            n = 512;
        }
        memcpy(stereo, pcm + done, (size_t)n * sizeof(int16_t));
        tts_shape(stereo, n);
        for (int i = n - 1; i >= 0; i--) {
            stereo[i * 2] = stereo[i];
            stereo[i * 2 + 1] = stereo[i];
        }
        audio_touch();
        if (esp_codec_dev_write(s_dev, stereo, n * 2 * (int)sizeof(int16_t)) != 0) {
            break;
        }
        done += n;
    }
    unlock_audio();
    return done;
}

static void ao_hw_close(void)
{
    /* Closing frees the rate: the next stream may ask for a different one, and that is decided once,
     * inside the manager, instead of by whoever happens to write first. */
    lock_audio();
    if (s_dev != NULL) {
        esp_codec_dev_close(s_dev);
        s_dev = NULL;
    }
    s_rate = 0;
    unlock_audio();
}

/* Start the output manager. Called from the first init; harmless afterwards. */
void tg_audio_out_boot(void)
{
    tg_ao_start(ao_hw_open, ao_hw_write, ao_hw_close);
}

/* One stream is kept open for one-shot sounds: a chime, a beep, a sentence. Opening and closing a
 * stream per call allocated and freed a 32 KB ring every time, which the player (four calls per
 * frame, fifty per second) turned into heap churn and a reset. */
static int s_oneshot = -1;
static int s_oneshot_rate;

static int oneshot_stream(int rate)
{
    if (s_oneshot >= 0 && s_oneshot_rate != rate) {
        tg_ao_close(s_oneshot);
        s_oneshot = -1;
    }
    if (s_oneshot < 0) {
        s_oneshot = tg_ao_open("snd", rate, TG_AO_PRIO_SPEECH);
        s_oneshot_rate = rate;
    }
    return s_oneshot;
}

int tg_audio_play(const int16_t *pcm, int samples)
{
    if (pcm == NULL || samples <= 0) {
        return 0;
    }
    /* One player at a time, enforced rather than assumed: the registry knows who has the speaker, so a second
     * request is refused here instead of interleaving into the first one's DMA. */
    if (tg_dev_acquire_prio("spk", "play", NULL, TG_DEV_PRIO_RECORDER) != 0) {
        ESP_LOGW(TAG, "speaker busy, play refused");
        return 0;
    }
    tg_audio_out_boot();
    const int rate = (s_rate > 0) ? s_rate : 24000;
    const int h = oneshot_stream(rate);
    if (h < 0) {
        tg_dev_release("spk", "play");
        return 0;
    }
    const int wrote = tg_ao_write(h, pcm, samples);
    tg_ao_drain(h);
    tg_dev_release("spk", "play");
    return wrote * (int)sizeof(int16_t);
}

/* Make sure the capture channel is enabled. Playback teardown and idle handling can leave it
 * disabled, and a consumer that keeps reading a disabled channel only produces errors. */
void tg_audio_rx_ensure(void)
{
    if (s_rx == NULL) {
        return;
    }
    if (s_rx_on) {
        /* Ours and already enabled: an "already enabled" answer here is success, not a fault. */
        return;
    }
    if (i2s_channel_enable(s_rx) == ESP_OK) {
        s_rx_on = true;
        return;
    }
    /* Only now is it worth assuming a half-torn-down channel. */
    i2s_channel_disable(s_rx);
    if (i2s_channel_enable(s_rx) == ESP_OK) {
        s_rx_on = true;
    } else {
        ESP_LOGW(TAG, "rx channel did not come back");
    }
}

/* ---- audio hub -------------------------------------------------------------------------
 *
 * Only one task may read the I2S RX channel: two readers is what used to reboot the board when
 * the assistant or the recorder started while the wake engine was listening. The hub task is now
 * the single reader, and it copies every block into one ring per subscriber, so the wake engine
 * and the recorder can both see the same audio at the same time instead of taking turns.
 */

#define TG_HUB_SUBS     3           /* 0 = wake engine / assistant, 1 = recorder, 2 = phone audio forwarding */
#define TG_HUB_SECONDS  2

/* ONE buffer for everyone.
 *
 * The hub appends to a single ring and publishes a monotonically increasing sample count; every reader
 * keeps its own cursor into that ring and advances only its own. So the microphone is copied once, the
 * memory is not multiplied by the number of subscribers, and one slow reader can only lose its own old
 * samples - it can never starve the others. */
static int16_t *s_hub_buf;                     /* shared ring, cap samples */
static int s_hub_cap;
static volatile uint32_t s_hub_total;          /* samples ever written (monotonic) */
static volatile uint32_t s_hub_cursor[TG_HUB_SUBS];
static volatile uint32_t s_hub_lost[TG_HUB_SUBS];
static volatile bool s_hub_cursor_init[TG_HUB_SUBS];
static volatile bool s_hub_run;

static void hub_publish(const int16_t *src, int n)
{
    if (s_hub_buf == NULL || s_hub_cap <= 0) {
        return;
    }
    uint32_t total = s_hub_total;
    for (int i = 0; i < n; i++) {
        s_hub_buf[total % (uint32_t)s_hub_cap] = src[i];
        total++;
    }
    s_hub_total = total;
}

static int hub_read(int sub, int16_t *dst, int n, int wait_ms)
{
    if (sub < 0 || sub >= TG_HUB_SUBS || s_hub_buf == NULL || s_hub_cap <= 0) {
        return 0;
    }
    const int64_t start = esp_timer_get_time();
    const int64_t deadline = (int64_t)wait_ms * 1000;
    int done = 0;
    while (done < n) {
        const uint32_t total = s_hub_total;
        uint32_t cursor = s_hub_cursor[sub];
        if (!s_hub_cursor_init[sub]) {
            /* First read from this subscriber: start from now, never replay a stale ring. */
            cursor = total;
            s_hub_cursor[sub] = cursor;
            s_hub_cursor_init[sub] = true;
        }
        /* If the writer has lapped us, skip the samples we can no longer see. */
        const uint32_t oldest = (total > (uint32_t)s_hub_cap) ? (total - (uint32_t)s_hub_cap) : 0;
        if ((int32_t)(cursor - oldest) < 0) {
            s_hub_lost[sub] += (uint32_t)(oldest - cursor);
            cursor = oldest;
            s_hub_cursor[sub] = cursor;
        }
        while (done < n && cursor != total) {
            dst[done++] = s_hub_buf[cursor % (uint32_t)s_hub_cap];
            cursor++;
        }
        s_hub_cursor[sub] = cursor;
        if (done >= n) {
            break;
        }
        if (wait_ms <= 0 || esp_timer_get_time() - start >= deadline) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return done;
}

static void audio_hub_task(void *arg)
{
    (void)arg;
    EXT_RAM_BSS_ATTR static int16_t block[512 * 2];      /* stereo frames from the codec */
    EXT_RAM_BSS_ATTR static int16_t mono[512];
    while (s_hub_run) {
        size_t got = 0;
        const esp_err_t err = i2s_channel_read(s_rx, block, sizeof(block), &got,
                                               pdMS_TO_TICKS(100));
        if (err != ESP_OK || got == 0) {
            s_last_read_err = (got == 0) ? -1 : (int)err;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        s_last_read_err = 0;
        const int frames = (int)(got / (2 * sizeof(int16_t)));
        for (int i = 0; i < frames && i < 512; i++) {
            mono[i] = block[i * 2];                      /* the left channel carries the mic */
        }
        const int nmono = frames < 512 ? frames : 512;
        hub_publish(mono, nmono);
        int64_t acc = 0;
        int peak = 0;
        for (int i = 0; i < nmono; i++) {
            const int v = mono[i] < 0 ? -mono[i] : mono[i];
            acc += (int64_t)v * v;
            if (v > peak) {
                peak = v;
            }
        }
        if (nmono > 0) {
            s_hub_rms = (int)sqrt((double)acc / nmono);
            if (peak > s_hub_peak) {
                s_hub_peak = peak;
                s_hub_peak_us = esp_timer_get_time();
            }
        }
    }
    s_hub_task = NULL;
    vTaskDelete(NULL);
}

static void audio_hub_start(void)
{
    if (s_hub_task != NULL || s_rx == NULL) {
        return;
    }
    const int cap = TG_HUB_SECONDS * (s_rate > 0 ? s_rate : 16000);
    if (s_hub_buf == NULL || s_hub_cap != cap) {
        if (s_hub_buf != NULL) {
            heap_caps_free(s_hub_buf);
            s_hub_buf = NULL;
        }
        s_hub_buf = tg_mem_alloc("audio.hub", (size_t)cap * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        s_hub_cap = cap;
        s_hub_total = 0;
        for (int i = 0; i < TG_HUB_SUBS; i++) {
            s_hub_cursor[i] = 0;
            s_hub_lost[i] = 0;
            s_hub_cursor_init[i] = false;
        }
    }
    s_hub_run = true;
    if (xTaskCreate(audio_hub_task, "tg_audio_hub", 4096, NULL, 6, &s_hub_task) != pdPASS) {
        s_hub_run = false;
        s_hub_task = NULL;
        ESP_LOGW(TAG, "audio hub task could not start");
        return;
    }
    /* The hub is what actually reads the microphone continuously, so it owns the lease while it runs - at the
     * lowest audio priority, which is what makes "a recording can interrupt the wake engine" a mechanism rather
     * than a hope. */
    tg_dev_acquire_prio("mic", "hub", NULL, TG_DEV_PRIO_WAKE);
}

static void audio_hub_stop(void)
{
    if (s_hub_task == NULL) {
        return;
    }
    s_hub_run = false;
    for (int i = 0; i < 100 && s_hub_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    tg_dev_release("mic", "hub");
}

int tg_audio_capture(int16_t *dst, int samples)
{
    return tg_audio_capture_sub(0, dst, samples);
}

/* Diagnostics for /ctl: the hub's state and both readers' cursors. */
void tg_audio_hub_diag(int *run, int *task, int *rd0, int *wr0, int *lost0,
                       int *rd1, int *wr1, int *lost1, int *err, int *cap)
{
    if (run) *run = s_hub_run ? 1 : 0;
    if (task) *task = (s_hub_task != NULL) ? 1 : 0;
    if (rd0) *rd0 = (int)s_hub_cursor[0];
    if (wr0) *wr0 = (int)s_hub_total;
    if (lost0) *lost0 = (int)s_hub_lost[0];
    if (rd1) *rd1 = (int)s_hub_cursor[1];
    if (wr1) *wr1 = (int)s_hub_total;
    if (lost1) *lost1 = (int)s_hub_lost[1];
    if (err) *err = s_last_read_err;
    if (cap) *cap = s_hub_cap;
}

/* Drop everything this subscriber has not read yet. The assistant uses it between turns: the answer it just spoke
 * is still sitting in the ring (and its reverb in the room), and the next question used to start with that voice. */
void tg_audio_drain(int sub)
{
    if (sub < 0 || sub >= TG_HUB_SUBS) {
        return;
    }
    s_hub_cursor[sub] = s_hub_total;
    s_hub_cursor_init[sub] = true;
    s_hub_lost[sub] = 0;
}

int tg_audio_capture_sub(int sub, int16_t *dst, int samples)
{
    if (dst == NULL || samples <= 0) {
        return 0;
    }
    /* The hub is the only reader of the receive channel. If it is not running yet - the first capture
     * can come before anything else asked for audio - start it here, because the fallback below reads
     * the channel directly and that is the path that cycles the channel and loses the audio. */
    if (s_hub_task == NULL && s_rx != NULL) {
        audio_hub_start();
    }
    if (sub >= 0 && sub < TG_HUB_SUBS && s_hub_buf != NULL && s_hub_task != NULL) {
        return hub_read(sub, dst, samples, 250);
    }
    if (s_rx == NULL) {
        return 0;
    }
    /* Held for the whole read: playback takes the same lock, so the two never touch the I2S
     * driver at the same time. The wake engine simply waits while the device speaks, which is
     * what it does anyway through tg_sr_pause. */
    lock_audio();
    EXT_RAM_BSS_ATTR static int16_t tmp[2048];
    int done = 0;
    while (done < samples) {
        int want = samples - done;
        if (want > (int)(sizeof(tmp) / (2 * sizeof(int16_t)))) {
            want = (int)(sizeof(tmp) / (2 * sizeof(int16_t)));
        }
        size_t got = 0;
        esp_err_t err = i2s_channel_read(s_rx, tmp, want * 2 * sizeof(int16_t),
                                         &got, pdMS_TO_TICKS(200));
        if (err != ESP_OK || got == 0) {
            /* The stream stops delivering after roughly two tenths of a second and comes back
             * as soon as the receive channel is cycled. Without this every capture - wake audio,
             * a recording, a /listen sample - ended after about 0.2 s. */
            i2s_channel_disable(s_rx);
            i2s_channel_enable(s_rx);
            got = 0;
            err = i2s_channel_read(s_rx, tmp, want * 2 * sizeof(int16_t), &got,
                                   pdMS_TO_TICKS(200));
        }
        if (err != ESP_OK || got == 0) {
            s_last_read_err = (got == 0) ? -1 : (int)err;
            break;
        }
        s_last_read_err = 0;
        const int frames_got = got / (2 * (int)sizeof(int16_t));
        for (int i = 0; i < frames_got; i++) {
            dst[done + i] = tmp[i * 2];
        }
        done += frames_got;
    }
    unlock_audio();
    return done;
}

int tg_audio_rate(void)
{
    return s_dev == NULL ? 0 : s_rate;
}


/* Play PCM that was produced at a different rate by resampling it to the codec's own
 * rate. Switching the codec to 24 kHz for TTS never sounded right on this board - the
 * ES8311 came back from esp_codec_dev_open with its dividers around the old rate, which
 * was heard as raspy audio - and it also left the microphone path in a state where the
 * wake word stopped working. Resampling here keeps one rate for everything. */
/* Streaming resampler state. The TTS audio arrives in slices, and resampling each slice
 * on its own restarted the phase every 85 ms - heard as a click, and as a whole it
 * sounded raspy. This keeps the filter history and the fractional position across
 * calls, so consecutive slices join seamlessly. */
/* recording buffer, kept across idle rounds but released when the assistant exits */
static volatile int s_last_rec_peak;
static volatile int s_last_rec_floor;    /* tracked room level */
static volatile int s_last_rec_thr;      /* speech threshold used */
static volatile int s_last_rec_speech_ms;   /* how much of it was speech */
static volatile int s_last_rec_total_ms;
static volatile int s_last_rec_mean;
static int16_t *s_listen_buf;
static int s_listen_cap;

void tg_audio_last_recording(int *peak, int *mean)
{
    *peak = s_last_rec_peak;
    *mean = s_last_rec_mean;
}

void tg_audio_last_recording_ex(int *peak, int *mean, int *speech_ms, int *total_ms)
{
    *peak = s_last_rec_peak;
    *mean = s_last_rec_mean;
    *speech_ms = s_last_rec_speech_ms;
    *total_ms = s_last_rec_total_ms;
}

void tg_audio_rec_vad(int *floor_rms, int *threshold)
{
    *floor_rms = s_last_rec_floor;
    *threshold = s_last_rec_thr;
}


/* Make sure the hub task is running: it is the only reader of the receive channel, and consumers
 * (wake engine, recorder, capture) read from its rings. Safe to call at any time. */
void tg_audio_hub_keepalive(void)
{
    if (s_hub_task == NULL && s_rx != NULL) {
        audio_hub_start();
    }
}

/* Real teardown, for shutdown only. */
void tg_audio_shutdown(void)
{
    audio_hub_stop();
}

void tg_audio_hub_keepalive(void);
void tg_audio_shutdown(void);

void tg_audio_release(void)
{
    /* The hub is deliberately NOT stopped here.
     *
     * tg_sr_restart() calls this on every rebuild of the wake model, and stopping the hub took away
     * the single reader of the receive channel: tg_audio_capture_sub() then fell back to reading the
     * channel itself, found it empty, cycled it, and the log filled with
     * "i2s_channel_enable: the channel has already enabled or not initialized" every 32 ms while no
     * audio ever arrived. The hub is cheap to keep running, it owns the channel, and every consumer
     * reads from its ring. A real teardown exists below for shutdown paths. */
    tg_audio_hub_keepalive();
    if (s_listen_buf != NULL) {
        heap_caps_free(s_listen_buf);
        s_listen_buf = NULL;
        s_listen_cap = 0;
    }
}

static int32_t s_rs_acc;          /* output-time owed, in units of the input rate */
static int s_rs_prev;             /* previous input sample for interpolation */
static int s_rs_xrate;            /* input rate the state belongs to */
static bool s_rs_ready;

static void rs_reset(int from_rate)
{
    s_rs_acc = 0;
    s_rs_prev = 0;
    s_rs_xrate = from_rate;
    s_rs_ready = false;
}

/* Play mono PCM of any rate: it is filtered (three tap low pass, which the decimation
 * needs) and resampled to the codec's rate with continuous state. */
/* ---- 系统播放流（TTS、提示音、网页播放） ------------------------------------------------
 *
 * 这些声音原来直接写编解码器，而应用程序的声音走输出管理器：两个写入口，各自按自己的时钟推进，
 * 于是"助手说话 + 应用放音乐"就互相穿插、卡顿、慢放。现在它们也进管理器，由混音器求和，
 * 优先级 SPEECH（高于应用的 APP，低于告警）。重采样交给混音器，这里按源速率建流即可。
 */
/* 直接写编解码器的次数：正常情况下应当一直不增长（混音器是唯一写入口）。 */
static volatile unsigned s_direct_writes;
unsigned tg_audio_direct_writes(void) { return s_direct_writes; }

static int s_sys_stream = -1;
static int s_sys_stream_rate;

static int sys_stream(int rate, int prio)
{
    if (rate <= 0) {
        rate = (s_rate > 0) ? s_rate : 16000;
    }
    if (s_sys_stream >= 0 && s_sys_stream_rate == rate) {
        return s_sys_stream;
    }
    if (s_sys_stream >= 0) {
        tg_ao_close(s_sys_stream);
        s_sys_stream = -1;
    }
    tg_audio_out_boot();
    s_sys_stream = tg_ao_open("sys", rate, prio);
    s_sys_stream_rate = (s_sys_stream >= 0) ? rate : 0;
    return s_sys_stream;
}

/* 走混音器；成功返回写入的采样数，不可用时返回 -1（调用方回退）。 */
static int play_through_mixer(const int16_t *pcm, int samples, int from_rate, int prio)
{
    const int h = sys_stream(from_rate, prio);
    if (h < 0) {
        return -1;
    }
    const int wrote = tg_ao_write(h, pcm, samples);
    tg_ao_drain(h);          /* the callers expect this function to be blocking */
    return wrote;
}

/* ---- streaming playback: TTS arrives while it is being spoken ---- */
int tg_audio_speech_open(int rate)
{
    if (rate <= 0) {
        rate = 24000;
    }
    audio_touch();
    return sys_stream(rate, TG_AO_PRIO_SPEECH);
}

int tg_audio_speech_write(int h, const int16_t *pcm, int samples)
{
    if (h < 0 || pcm == NULL || samples <= 0) {
        return -1;
    }
    audio_touch();
    return tg_ao_write(h, pcm, samples);
}

void tg_audio_speech_drain(int h)
{
    if (h >= 0) {
        tg_ao_drain(h);
    }
}

int tg_audio_play_rate(const int16_t *pcm, int samples, int from_rate)
{
    if (pcm == NULL || samples <= 0) {
        return 0;
    }
    /* The assistant's speech, chimes and the web player all come through here. Mixing them with whatever
     * an application is playing is the whole point: one writer, one clock. */
    {
        audio_touch();
        const int mixed = play_through_mixer(pcm, samples, from_rate, TG_AO_PRIO_SPEECH);
        if (mixed >= 0) {
            return (int)((int64_t)mixed * 2);   /* the caller compares bytes, the mixer counts samples */
        }
    }
    if (s_dev == NULL) {
        return 0;
    }
    s_direct_writes++;
    /* Playback is written into the DMA queue, and a write returns as soon as the queue took
     * the data - so the caller used to start listening while the answer was still coming out
     * of the speaker. The wall clock is the only reliable end-of-playback signal here: the
     * tail below keeps this call busy until the last sample has been heard. */
    const int64_t play_start_us = esp_timer_get_time();
    const int play_rate = (from_rate > 0) ? from_rate : s_rate;
    /* Unmute and switch the amplifier on. tg_audio_idle() mutes both when a turn ends,
     * and this path used to write straight into the codec, so every spoken answer was
     * played into a muted output: the byte counters looked perfect and nothing was heard. */
    audio_touch();
    if (from_rate <= 0 || from_rate == s_rate) {
        return tg_audio_play(pcm, samples);
    }
    if (!s_rs_ready || s_rs_xrate != from_rate) {
        rs_reset(from_rate);
    }

    EXT_RAM_BSS_ATTR static int16_t stereo[1024];
    int out_n = 0;
    int written = 0;

    for (int k = 0; k < samples; k++) {
        const int x = pcm[k];
        if (!s_rs_ready) {
            s_rs_prev = x;
            s_rs_ready = true;
            continue;
        }
        const int cur = x;
        /* One output sample is produced every from_rate/s_rate input samples. The
         * accumulator counts output-time in units of the input rate, so the ratio is
         * exact: 24 kHz to 16 kHz emits two samples for every three inputs. The earlier
         * version had the emit condition inverted and produced nearly twice as many
         * samples as it should, which is exactly what "the speech is slowed down" is. */
        s_rs_acc += s_rate;
        while (s_rs_acc >= from_rate) {
            s_rs_acc -= from_rate;
            const int frac = (int)(((int64_t)s_rs_acc * 256) / from_rate);
            int v = s_rs_prev + (((cur - s_rs_prev) * frac) >> 8);
            stereo[out_n * 2] = (int16_t)v;
            stereo[out_n * 2 + 1] = (int16_t)v;
            out_n++;
            if (out_n >= 512) {
                if (esp_codec_dev_write(s_dev, stereo,
                                        out_n * 2 * (int)sizeof(int16_t)) != 0) {
                    return written;
                }
                written += out_n * (int)sizeof(int16_t);
                out_n = 0;
            }
        }
        /* a two tap average before the decimation: cheap anti-aliasing */
        s_rs_prev = (cur + s_rs_prev) / 2;
    }
    if (out_n > 0) {
        if (esp_codec_dev_write(s_dev, stereo, out_n * 2 * (int)sizeof(int16_t)) == 0) {
            written += out_n * (int)sizeof(int16_t);
        }
    }
    /* Wait for the queue to drain: the codec path buffers a few hundred milliseconds. */
    {
        const int64_t elapsed_us = esp_timer_get_time() - play_start_us;
        const int64_t total_us = (int64_t)samples * 1000000 / (play_rate > 0 ? play_rate : 16000);
        int64_t remain_us = total_us - elapsed_us;
        if (remain_us > 0) {
            if (remain_us > 3000000) {
                remain_us = 3000000;      /* never hang a session on a bad sample count */
            }
            vTaskDelay(pdMS_TO_TICKS((remain_us + 999) / 1000));
        }
    }

    return written;
}


/* Short rising two-note chime: the wearer needs to know the glasses heard them before
 * they start speaking. */
int tg_audio_chime(void)
{
    if (!tg_audio_init(16000)) {
        return -1;
    }
    tg_audio_tone(880, 70);
    tg_audio_tone(1320, 110);
    return 0;
}

/* Record until the wearer stops talking. Speech is anything above gate; once heard, a
 * run of silence_ms of quiet ends the capture, so a reply does not take a fixed three
 * seconds and a long sentence is not cut. Returns the number of samples captured. */
/* One turn of listening, ended by voice activity rather than by a clock.

 * The browser style of the open source assistants (xiaozhi-esp32 and friends) streams the
 * microphone continuously and lets a server-side VAD decide when speech ended. This device
 * uses a batch ASR endpoint, so the endpointing has to happen here, and it has to work in
 * a quiet room and a noisy one without being told which it is.
 *
 * The room level is therefore tracked as the 25th percentile of the last forty chunks, not
 * as a single slowly-decaying number: a percentile ignores the loud chunks and follows the
 * quiet ones, so it settles on the true floor within a couple of seconds in any room.
 * Speech is 2.2x that floor. Once speech starts, the end of the turn is 1 s of level below
 * a quarter of the loudest speech chunk of the turn - that adapts to the wearer's voice,
 * the microphone gain and the room, none of which are known in advance.
 */
int tg_audio_listen(int16_t *dst, int max_samples, int gate, int silence_ms,
                    void (*on_level)(int rms, void *user), void *user)
{
    return tg_audio_listen_ex(dst, max_samples, gate, silence_ms, 6000, on_level, user);
}

static int tg_audio_listen_inner(int16_t *dst, int max_samples, int gate, int silence_ms,
                                 int no_speech_ms, void (*on_level)(int rms, void *user), void *user);

/* Listening means using the microphone, so it is taken through the registry first.
 *
 * The hub holds the microphone at TG_DEV_PRIO_WAKE; this claim outranks it and therefore always succeeds while the
 * wake engine alone is listening, and fails - visibly, with a log line - when an assistant turn already holds it
 * at a higher priority. A capture that cannot get the device does not record, which is the whole point. */
int tg_audio_listen_ex(int16_t *dst, int max_samples, int gate, int silence_ms,
                       int no_speech_ms, void (*on_level)(int rms, void *user), void *user)
{
    int claim_rate = 16000;
    if (tg_dev_acquire_prio("mic", "listen", &claim_rate, TG_DEV_PRIO_ASSISTANT) != 0) {
        ESP_LOGW(TAG, "listen: microphone is held by someone more important, not recording");
        return 0;
    }
    const int n = tg_audio_listen_inner(dst, max_samples, gate, silence_ms, no_speech_ms, on_level, user);
    tg_dev_release("mic", "listen");
    return n;
}

static int tg_audio_listen_inner(int16_t *dst, int max_samples, int gate, int silence_ms,
                                 int no_speech_ms, void (*on_level)(int rms, void *user), void *user)
{
    if (!tg_audio_init(16000) || dst == NULL || max_samples <= 0) {
        return 0;
    }
    const int chunk = 1600;                  /* 100 ms at 16 kHz */
    const int min_ms = 1500;                 /* do not cut off the first word */
    if (silence_ms <= 0) {
        silence_ms = 1000;                   /* a little longer than the 700 ms reference */
    }

    enum { VAD_HIST = 40 };
    static int hist[VAD_HIST];
    static int hist_n;
    static int hist_i;
    if (hist_n < VAD_HIST) {
        /* start from the gate the caller suggested so the first turn is not blind */
        for (int i = hist_n; i < VAD_HIST; i++) {
            hist[i] = gate > 0 ? gate : 250;
        }
        hist_n = VAD_HIST;
    }

    int done = 0;
    int quiet_ms = 0;
    int speech_ms = 0;
    int speech_peak = 0;
    bool heard = false;
    int loud_chunks = 0;
    int first_loud = -1;              /* sample index of the first speech chunk */
    int last_loud = -1;               /* end of the last one */
    int peak_rms = 0;
    long sum_rms = 0;
    int n_chunks = 0;
    int floor_now = 250;
    int thr = 300;

    while (done + chunk <= max_samples) {
        const int got = tg_audio_capture(dst + done, chunk);
        if (got <= 0) {
            break;
        }
        double acc = 0;
        for (int i = 0; i < got; i++) {
            const int32_t v = dst[done + i];
            acc += (double)v * v;
        }
        const int rms = (int)sqrt(acc / got);
        done += got;
        sum_rms += rms;
        n_chunks++;
        if (rms > peak_rms) {
            peak_rms = rms;
        }

        /* noise floor: 25th percentile of the recent history */
        hist[hist_i] = rms;
        hist_i = (hist_i + 1) % VAD_HIST;
        int sorted[VAD_HIST];
        memcpy(sorted, hist, sizeof(sorted));
        for (int a = 1; a < VAD_HIST; a++) {          /* insertion sort, 40 values */
            const int v = sorted[a];
            int b = a - 1;
            while (b >= 0 && sorted[b] > v) {
                sorted[b + 1] = sorted[b];
                b--;
            }
            sorted[b + 1] = v;
        }
        floor_now = sorted[VAD_HIST / 4];
        thr = floor_now * 22 / 10;
        if (thr < 300) {
            thr = 300;
        }

        if (on_level != NULL) {
            on_level(rms, user);
        }

        if (rms > thr) {
            if (loud_chunks < 3) {
                loud_chunks++;
            }
            if (loud_chunks >= 2) {
                heard = true;
            }
            speech_ms += 100;
            if (first_loud < 0) {
                first_loud = done - got;
            }
            last_loud = done;
        }
        if (heard && rms > speech_peak) {
            speech_peak = rms;
        }

        int end_thr = speech_peak / 4;
        if (end_thr < thr) {
            end_thr = thr;
        }
        if (rms < end_thr) {
            quiet_ms += 100;
        } else {
            quiet_ms = 0;
        }

        const int elapsed_ms = done / 16;
        if (elapsed_ms >= min_ms) {
            if (heard && quiet_ms >= silence_ms) {
                break;                            /* said what there was to say */
            }
            if (!heard && elapsed_ms > no_speech_ms) {
                break;                            /* nobody spoke (the follow-up rounds wait 2 s) */
            }
        }
    }

    /* Send only the speech: a recording that is mostly silence is what the service
     * returned an empty transcript for, and the tail of the previous answer is silence
     * with words in it. Two hundred milliseconds of margin on each side keeps the
     * consonants of the first and last word. */
    if (first_loud >= 0 && last_loud > first_loud) {
        const int margin = 3200;
        int from = first_loud - margin;
        int to = last_loud + margin;
        if (from < 0) {
            from = 0;
        }
        if (to > done) {
            to = done;
        }
        const int trimmed = to - from;
        if (trimmed > 3200 && trimmed < done) {
            memmove(dst, dst + from, (size_t)trimmed * sizeof(int16_t));
            done = trimmed;
        }
    }

    s_last_rec_peak = peak_rms;
    s_last_rec_mean = n_chunks ? (int)(sum_rms / n_chunks) : 0;
    s_last_rec_speech_ms = speech_ms;
    s_last_rec_total_ms = done / 16;
    s_last_rec_floor = floor_now;
    s_last_rec_thr = thr;
    return done;
}

/* Mute the codec and cut the amplifier. Called when playback is finished: with the
 * amplifier left on, its idle noise floor is what was heard as a snowy hiss. */
void tg_audio_idle(void)
{
    if (s_dev != NULL) {
        esp_codec_dev_set_out_mute(s_dev, true);
    }
    gpio_set_level(TG_AMP_GPIO, 0);
}

int tg_audio_last_read_error(void)
{
    return s_last_read_err;
}

/* Bypass the codec helper and read the I2S bus itself: if this yields samples but
 * esp_codec_dev_read does not, the problem is in the helper, not the microphone. */
void tg_audio_set_level_source(void (*fn)(int *rms, int *peak))
{
    s_level_source = fn;
}

void tg_audio_raw_level(int ms, int *rms, int *peak)
{
    if (s_rx != NULL && s_hub_task == NULL && s_level_source != NULL) {
        int r = 0, p = 0;
        s_level_source(&r, &p);
        if (rms != NULL) {
            *rms = r;
        }
        if (peak != NULL) {
            *peak = p;
        }
        (void)ms;
        return;
    }
    if (s_rx != NULL && s_hub_task != NULL) {
        if (rms != NULL) {
            *rms = s_hub_rms;
        }
        if (peak != NULL) {
            const int64_t age = esp_timer_get_time() - s_hub_peak_us;
            *peak = (age < 500000) ? s_hub_peak : 0;
        }
        (void)ms;
        return;
    }
    *rms = 0;
    *peak = 0;
    if (s_rx == NULL) {
        return;
    }
    EXT_RAM_BSS_ATTR static int16_t buf[1024];
    const int want = (s_rate / 1000) * 10 * 2 * (int)sizeof(int16_t);   /* 10 ms stereo */
    double acc = 0;
    int n = 0;
    int pk = 0;
    for (int block = 0; block < ms / 10; block++) {
        size_t got = 0;
        const esp_err_t err = i2s_channel_read(s_rx, buf,
                                               want > (int)sizeof(buf) ? (int)sizeof(buf) : want,
                                               &got, pdMS_TO_TICKS(50));
        if (err != ESP_OK || got == 0) {
            ESP_LOGW(TAG, "raw i2s read err=%d got=%u", (int)err, (unsigned)got);
            s_last_read_err = got == 0 ? -1 : (int)err;
            break;
        }
        const int cnt = got / (int)sizeof(int16_t);
        for (int i = 0; i < cnt; i++) {
            const int v = buf[i];
            acc += (double)v * v;
            if (abs(v) > pk) {
                pk = abs(v);
            }
        }
        n += cnt;
    }
    if (n > 0) {
        *rms = (int)sqrt(acc / n);
    }
    *peak = pk;
}

int tg_audio_tone(int freq, int ms)
{
    if (!tg_audio_init(16000)) {
        return -1;
    }
    const int total = (s_rate * ms) / 1000;
    EXT_RAM_BSS_ATTR static int16_t buf[1024];
    int done = 0;
    int phase = 0;
    while (done < total) {
        int n = total - done;
        if (n > (int)(sizeof(buf) / sizeof(buf[0]))) {
            n = (int)(sizeof(buf) / sizeof(buf[0]));
        }
        for (int i = 0; i < n; i++) {
            /* 0.25 amplitude: loud enough to hear, far from clipping */
            buf[i] = (int16_t)(7100.0f * sinf(2.0f * (float)M_PI * freq *
                                              (float)phase / (float)s_rate));
            phase++;
        }
        done += tg_audio_play(buf, n) / (int)sizeof(int16_t);
    }
    return done;
}

/* ------------------------------------------------------------ python bindings */

#include "py/runtime.h"

/* The output manager owns the codec once it has opened it: a stream's rate is handled by resampling, not
 * by reconfiguring the hardware underneath a block that is being written. */
static int s_py_rate = 16000;

static mp_obj_t py_audio_init(size_t n_args, const mp_obj_t *args)
{
    const int rate = (n_args >= 1) ? mp_obj_get_int(args[0]) : 16000;
    s_py_rate = rate;
    if (tg_ao_hw_rate() != 0) {
        return mp_obj_new_bool(true);
    }
    return mp_obj_new_bool(tg_audio_init(rate));
}

static mp_obj_t py_audio_rms(void)
{
    int rms = 0, peak = 0;
    tg_audio_level(100, &rms, &peak);
    mp_obj_t t[2] = { mp_obj_new_int(rms), mp_obj_new_int(peak) };
    return mp_obj_new_tuple(2, t);
}

static mp_obj_t py_audio_tone(size_t n_args, const mp_obj_t *args)
{
    const int freq = (n_args >= 1) ? mp_obj_get_int(args[0]) : 440;
    const int ms = (n_args >= 2) ? mp_obj_get_int(args[1]) : 300;
    return mp_obj_new_int(tg_audio_tone(freq, ms));
}

/* One persistent stream for everything a Python application plays.
 *
 * This used to call tg_audio_play(), which writes the codec directly and therefore bypasses the output
 * manager entirely. Two writers on one I2S - the application and the assistant's speech - is what made
 * Bad Apple's music stutter and slow down while TTS was talking: neither writer got a continuous clock.
 * Opening and closing a stream per call would churn at frame rate, so the stream stays open and the
 * manager mixes it like any other. */
static int s_py_pcm_stream = -1;
static int s_py_pcm_rate;

static int py_pcm_stream(int rate)
{
    if (rate <= 0) {
        rate = 16000;
    }
    if (s_py_pcm_stream >= 0 && s_py_pcm_rate == rate) {
        return s_py_pcm_stream;
    }
    if (s_py_pcm_stream >= 0) {
        tg_ao_close(s_py_pcm_stream);
        s_py_pcm_stream = -1;
    }
    tg_audio_out_boot();
    s_py_pcm_stream = tg_ao_open("pcm", rate, TG_AO_PRIO_APP);
    s_py_pcm_rate = (s_py_pcm_stream >= 0) ? rate : 0;
    return s_py_pcm_stream;
}

static mp_obj_t py_audio_play(mp_obj_t buf_in)
{
    mp_buffer_info_t bi;
    mp_get_buffer_raise(buf_in, &bi, MP_BUFFER_READ);
    const int samples = (int)(bi.len / sizeof(int16_t));
    if (samples <= 0) {
        return mp_obj_new_int(0);
    }
    int rate = tg_audio_rate();
    const int h = py_pcm_stream(rate);
    if (h < 0) {
        /* No manager: fall back to the direct path rather than going silent. */
        return mp_obj_new_int(tg_audio_play((const int16_t *)bi.buf, samples));
    }
    const int wrote = tg_ao_write(h, (const int16_t *)bi.buf, samples);
    tg_ao_drain(h);              /* same blocking behaviour the direct call had */
    return mp_obj_new_int(wrote);
}



/* ---------------------------------------------------------------- streaming playback
 *
 * tg_audio_play() writes straight to I2S and blocks until the buffer has been clocked out, so a
 * caller that also has to draw cannot use it: the panel freezes for the length of every chunk.
 * This is the other mode - a ring buffer fed by the caller and drained by a task of its own, so
 * video and sound run at the same time. Used by the Bad Apple app, and useful for anything else
 * that plays a long file.
 */
#define STREAM_RING_SAMPLES (256 * 1024)   /* ~16 s at 16 kHz: generous, to survive a slow frame */

static int16_t *s_st_ring;
static volatile int s_st_head;             /* read position, by the audio task */
static volatile int s_st_tail;             /* write position, by the caller */
static volatile int s_st_rate;
static volatile bool s_st_run;
static SemaphoreHandle_t s_st_lock;
static SemaphoreHandle_t s_st_wake;
static TaskHandle_t s_st_task;

static void stream_task(void *arg)
{
    (void)arg;
    static int16_t chunk[512];
    while (s_st_run) {
        int take = 0;
        if (s_st_lock != NULL && xSemaphoreTake(s_st_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
            const int avail = s_st_tail - s_st_head;
            take = (avail > (int)(sizeof(chunk) / sizeof(chunk[0])))
                       ? (int)(sizeof(chunk) / sizeof(chunk[0])) : avail;
            for (int i = 0; i < take; i++) {
                const int idx = (s_st_head + i) % STREAM_RING_SAMPLES;
                chunk[i] = (idx >= 0) ? s_st_ring[idx] : 0;
            }
            s_st_head += take;
            xSemaphoreGive(s_st_lock);
        }
        if (take > 0) {
            tg_audio_play(chunk, take);
        } else {
            xSemaphoreTake(s_st_wake, pdMS_TO_TICKS(10));
        }
    }
    s_st_task = NULL;
    vTaskDelete(NULL);
}

/* The wake engine reads the same I2S channel. Two readers of one channel is what reboots this
 * board, so streaming pauses it first and lets it back when the stream closes - the same hand-over
 * the assistant does before it speaks. */
extern void tg_sr_pause(void);
extern void tg_sr_resume(void);

bool tg_audio_stream_open(int rate)
{
    if (rate < 8000 || rate > 48000) {
        return false;
    }
    tg_sr_pause();
    vTaskDelay(pdMS_TO_TICKS(80));         /* let the listen loop leave its read */
    if (!tg_audio_init(rate)) {
        tg_sr_resume();
        return false;
    }
    if (s_st_ring == NULL) {
        s_st_ring = tg_mem_alloc("audio.stream", STREAM_RING_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (s_st_ring == NULL) {
            return false;
        }
        s_st_lock = xSemaphoreCreateMutex();
        s_st_wake = xSemaphoreCreateBinary();
        if (s_st_lock == NULL || s_st_wake == NULL) {
            return false;
        }
    }
    s_st_head = s_st_tail = 0;
    s_st_rate = rate;
    s_st_run = true;
    if (s_st_task == NULL) {
        xTaskCreate(stream_task, "tg_audio_st", 4096, NULL, 3, &s_st_task);
    }
    return s_st_task != NULL;
}

/* Copy PCM in, blocking while the ring is full. Returns the samples accepted. */
int tg_audio_stream_write(const int16_t *pcm, int samples)
{
    if (!s_st_run || s_st_ring == NULL || samples <= 0) {
        return 0;
    }
    int done = 0;
    while (done < samples) {
        int room = 0;
        if (xSemaphoreTake(s_st_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
            room = STREAM_RING_SAMPLES - (s_st_tail - s_st_head);
            if (room > samples - done) {
                room = samples - done;
            }
            for (int i = 0; i < room; i++) {
                s_st_ring[(s_st_tail + i) % STREAM_RING_SAMPLES] = pcm[done + i];
            }
            s_st_tail += room;
            xSemaphoreGive(s_st_lock);
        }
        if (room > 0) {
            done += room;
            xSemaphoreGive(s_st_wake);
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));      /* ring full: let the task drain it */
        }
    }
    return done;
}

int tg_audio_stream_queued(void)
{
    return s_st_tail - s_st_head;
}

int tg_audio_stream_rate(void)
{
    return s_st_rate;
}

/* Stop feeding, wait for what is already queued to finish, then shut the task down. */
void tg_audio_stream_close(void)
{
    if (!s_st_run) {
        return;
    }
    for (int i = 0; i < 400 && (s_st_tail - s_st_head) > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s_st_run = false;
    if (s_st_wake != NULL) {
        xSemaphoreGive(s_st_wake);
    }
    for (int i = 0; i < 100 && s_st_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s_st_head = s_st_tail = 0;
    tg_audio_idle();
    tg_sr_resume();                        /* hand the microphone back */
}

/* record(ms) -> bytes of 16-bit mono PCM at the current rate */
static mp_obj_t py_audio_record(mp_obj_t ms_in)
{
    const int ms = mp_obj_get_int(ms_in);
    if (ms <= 0 || ms > 20000) {
        mp_raise_ValueError(MP_ERROR_TEXT("ms out of range"));
    }
    if (!tg_audio_init(16000)) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("audio not ready"));
    }
    const int samples = (s_rate * ms) / 1000;
    /* 3 s of audio is 96 KB. m_new() comes from malloc(), which on ESP-IDF is internal
     * RAM - the same pool the WiFi stack, TLS and the display DMA need - and taking it
     * from there corrupted the heap. PSRAM is where this belongs. */
    int16_t *buf = heap_caps_malloc((size_t)samples * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc((size_t)samples * sizeof(int16_t), MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("record buffer"));
    }
    const int got = tg_audio_capture(buf, samples);
    mp_obj_t out = mp_obj_new_bytes((const byte *)buf, got * (int)sizeof(int16_t));
    heap_caps_free(buf);
    return out;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_audio_record_obj, py_audio_record);

static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_audio_init_obj, 0, 1, py_audio_init);
static MP_DEFINE_CONST_FUN_OBJ_0(py_audio_rms_obj, py_audio_rms);
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_audio_tone_obj, 0, 2, py_audio_tone);
/* play_rate(bytes, rate): play mono PCM produced at another rate */
static mp_obj_t py_audio_play_rate(mp_obj_t buf_in, mp_obj_t rate_in)
{
    mp_buffer_info_t bi;
    mp_get_buffer_raise(buf_in, &bi, MP_BUFFER_READ);
    const int rate = mp_obj_get_int(rate_in);
    /* 0 used to be passed through to i2s_bringup(), which cannot configure a 0 Hz clock,
     * so playback of 24 kHz TTS never happened. The codec rate is fixed at 16 kHz. */
    if (!tg_audio_init(16000)) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("audio not ready"));
    }
    return mp_obj_new_int(tg_audio_play_rate((const int16_t *)bi.buf,
                                             (int)(bi.len / sizeof(int16_t)), rate));
}

static mp_obj_t py_audio_chime(void)
{
    return mp_obj_new_int(tg_audio_chime());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_audio_chime_obj, py_audio_chime);

/* listen(max_ms) -> bytes: records until the wearer pauses */
static mp_obj_t py_audio_listen(mp_obj_t max_in)
{
    const int max_ms = mp_obj_get_int(max_in);
    if (max_ms <= 0 || max_ms > 120000) {
        mp_raise_ValueError(MP_ERROR_TEXT("max_ms out of range"));
    }
    /* 120 s is the service limit for one transcription request; the buffer is in PSRAM
     * (120 s is 3.8 MB) so a long explanation is not cut off. */
    const int cap = (16000 * max_ms) / 1000;
    /* One buffer for the lifetime of the session. Allocating and freeing up to 1.4 MB
     * on every idle listening round fragmented PSRAM until the device rebooted. */
    if (s_listen_buf == NULL || s_listen_cap < cap) {
        if (s_listen_buf != NULL) {
            heap_caps_free(s_listen_buf);
            s_listen_buf = NULL;
        }
        s_listen_buf = tg_mem_alloc("audio.listen", (size_t)cap * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_listen_cap = (s_listen_buf != NULL) ? cap : 0;
    }
    int16_t *buf = s_listen_buf;
    if (buf == NULL) {
        mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("listen buffer"));
    }
    /* gate 1200: this board's room noise measures 250-600 after a TTS turn, so a
     * lower threshold made listen() wait for the full window every time */
    /* 2 s of silence ends the recording: long enough to survive a pause between
     * sentences, short enough that the wearer is not kept waiting. */
    const int got = tg_audio_listen(buf, cap, 0, 2000, NULL, NULL);
    mp_obj_t out = mp_obj_new_bytes((const byte *)buf, got * (int)sizeof(int16_t));
    return out;                       /* the C buffer stays for the next round */
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_audio_listen_obj, py_audio_listen);
static mp_obj_t py_audio_idle(void)
{
    tg_audio_idle();
    return mp_const_none;
}
static mp_obj_t py_audio_release(void)
{
    /* Never tear the codec down under the output manager: it closes the hardware itself when the last
     * stream closes, and closing it here cut the assistant's speech mid-sentence. */
    if (tg_ao_hw_rate() != 0) {
        return mp_const_none;
    }
    tg_audio_release();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_audio_release_obj, py_audio_release);
static MP_DEFINE_CONST_FUN_OBJ_0(py_audio_idle_obj, py_audio_idle);
static MP_DEFINE_CONST_FUN_OBJ_1(py_audio_play_obj, py_audio_play);
static MP_DEFINE_CONST_FUN_OBJ_2(py_audio_play_rate_obj, py_audio_play_rate);


static mp_obj_t py_stream_open(mp_obj_t rate_in)
{
    return mp_obj_new_bool(tg_audio_stream_open(mp_obj_get_int(rate_in)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_stream_open_obj, py_stream_open);

static mp_obj_t py_stream_write(mp_obj_t buf_in)
{
    mp_buffer_info_t bi;
    mp_get_buffer_raise(buf_in, &bi, MP_BUFFER_READ);
    return mp_obj_new_int(tg_audio_stream_write((const int16_t *)bi.buf,
                                                (int)(bi.len / sizeof(int16_t))));
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_stream_write_obj, py_stream_write);

static mp_obj_t py_stream_queued(void)
{
    return mp_obj_new_int(tg_audio_stream_queued());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_stream_queued_obj, py_stream_queued);

static mp_obj_t py_stream_close(void)
{
    tg_audio_stream_close();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_stream_close_obj, py_stream_close);


/* ---- streams for applications ---------------------------------------------------------------
 *
 * A media player should not call play() per chunk: that is a queue round trip per chunk and, before
 * the one-shot stream above, an allocation per call. These four functions give a caller a stream of
 * its own for as long as it needs it.
 */
static mp_obj_t py_out_open(mp_obj_t rate_in, mp_obj_t name_in)
{
    const int rate = mp_obj_get_int(rate_in);
    const char *name = mp_obj_str_get_str(name_in);
    tg_audio_out_boot();
    return mp_obj_new_int(tg_ao_open(name, rate, TG_AO_PRIO_APP));
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_out_open_obj, py_out_open);

static mp_obj_t py_out_write(mp_obj_t h_in, mp_obj_t buf_in)
{
    mp_buffer_info_t bi;
    mp_get_buffer_raise(buf_in, &bi, MP_BUFFER_READ);
    return mp_obj_new_int(tg_ao_write(mp_obj_get_int(h_in), (const int16_t *)bi.buf,
                                      (int)(bi.len / sizeof(int16_t))));
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_out_write_obj, py_out_write);

static mp_obj_t py_out_queued(mp_obj_t h_in)
{
    return mp_obj_new_int(tg_ao_queued(mp_obj_get_int(h_in)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_out_queued_obj, py_out_queued);

static mp_obj_t py_out_drain(mp_obj_t h_in)
{
    tg_ao_drain(mp_obj_get_int(h_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_out_drain_obj, py_out_drain);

static mp_obj_t py_out_close(mp_obj_t h_in)
{
    tg_ao_close(mp_obj_get_int(h_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_out_close_obj, py_out_close);

static mp_obj_t py_out_active(void)
{
    return mp_obj_new_str(tg_ao_active(), strlen(tg_ao_active()));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_out_active_obj, py_out_active);

static const mp_rom_map_elem_t audio_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_audio) },
    { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&py_audio_init_obj) },
    { MP_ROM_QSTR(MP_QSTR_rms), MP_ROM_PTR(&py_audio_rms_obj) },
    { MP_ROM_QSTR(MP_QSTR_tone), MP_ROM_PTR(&py_audio_tone_obj) },
    { MP_ROM_QSTR(MP_QSTR_play), MP_ROM_PTR(&py_audio_play_obj) },
    { MP_ROM_QSTR(MP_QSTR_chime), MP_ROM_PTR(&py_audio_chime_obj) },
    { MP_ROM_QSTR(MP_QSTR_idle), MP_ROM_PTR(&py_audio_idle_obj) },
    { MP_ROM_QSTR(MP_QSTR_release), MP_ROM_PTR(&py_audio_release_obj) },
    { MP_ROM_QSTR(MP_QSTR_out_open), MP_ROM_PTR(&py_out_open_obj) },
    { MP_ROM_QSTR(MP_QSTR_out_write), MP_ROM_PTR(&py_out_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_out_queued), MP_ROM_PTR(&py_out_queued_obj) },
    { MP_ROM_QSTR(MP_QSTR_out_drain), MP_ROM_PTR(&py_out_drain_obj) },
    { MP_ROM_QSTR(MP_QSTR_out_close), MP_ROM_PTR(&py_out_close_obj) },
    { MP_ROM_QSTR(MP_QSTR_out_active), MP_ROM_PTR(&py_out_active_obj) },
    { MP_ROM_QSTR(MP_QSTR_stream_open), MP_ROM_PTR(&py_stream_open_obj) },
    { MP_ROM_QSTR(MP_QSTR_stream_write), MP_ROM_PTR(&py_stream_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_stream_queued), MP_ROM_PTR(&py_stream_queued_obj) },
    { MP_ROM_QSTR(MP_QSTR_stream_close), MP_ROM_PTR(&py_stream_close_obj) },
    { MP_ROM_QSTR(MP_QSTR_listen), MP_ROM_PTR(&py_audio_listen_obj) },
    { MP_ROM_QSTR(MP_QSTR_play_rate), MP_ROM_PTR(&py_audio_play_rate_obj) },
    { MP_ROM_QSTR(MP_QSTR_record), MP_ROM_PTR(&py_audio_record_obj) },
};
static MP_DEFINE_CONST_DICT(audio_globals, audio_globals_table);

const mp_obj_module_t mp_module_audio = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&audio_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_audio, mp_module_audio);void tg_audio_set_in_gain(float db)
{
    if (db < 0.0f) {
        db = 0.0f;
    }
    if (db > 42.0f) {
        db = 42.0f;
    }
    s_in_gain_db = db;
    if (s_dev != NULL) {
        esp_codec_dev_set_in_gain(s_dev, db);
    }
}

float tg_audio_in_gain(void)
{
    return s_in_gain_db;
}



/* Diagnostics: how many samples the wake engine's ring had to drop. A non-zero value means the
 * decoder is being fed a discontinuous stream, which is exactly what makes wake unreliable. */
int tg_audio_hub_lost(int sub)
{
    if (sub < 0 || sub >= TG_HUB_SUBS) {
        return -1;
    }
    if (sub < 0 || sub >= TG_HUB_SUBS) {
        return 0;
    }
    return (int)s_hub_lost[sub];
}

int tg_audio_hub_running(void)
{
    return s_hub_task != NULL;
}

/* Direct codec register access, for diagnosing the microphone path: the gain helper writes one
 * register, but what the chip really holds is what decides how loud the microphone is. */
int tg_audio_reg_read(int reg, int *val)
{
    if (s_dev == NULL || val == NULL) {
        return -1;
    }
    return esp_codec_dev_read_reg(s_dev, reg, val);
}

int tg_audio_reg_write(int reg, int val)
{
    if (s_dev == NULL) {
        return -1;
    }
    return esp_codec_dev_write_reg(s_dev, reg, val);
}
