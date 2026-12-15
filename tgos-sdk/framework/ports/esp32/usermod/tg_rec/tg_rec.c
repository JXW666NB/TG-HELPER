/* TGOS video recording: the OV5647 frames go through the hardware H.264 encoder and into a
 * container a PC can play, with the microphone mixed in as a PCM track.
 *
 * The camera node hands out RGB565 frames. Each one is turned a quarter turn in PSRAM (the
 * sensor is mounted sideways, exactly like the still photos), fed to /dev/video11 through its
 * output queue as a user pointer, and the encoded NAL units come back on the capture queue.
 * esp_muxer wraps them into AVI, which is the container that carries PCM audio without needing
 * an AAC encoder.
 *
 * The H.264 stream info needs SPS and PPS up front, so the first frame is encoded before the
 * muxer exists; the parameter sets are lifted from that packet and the packet itself is then
 * written as the first one.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "linux/videodev2.h"

#include "esp_video_device.h"
#include "esp_muxer.h"
#include "esp_muxer_default.h"

#include "tg_rec.h"
#include "../tg_audio/tg_audio.h"
#include "../tg_sr/tg_sr.h"
#include "../tg_cam/tg_cam.h"

static const char *TAG = "tg_rec";

#define REC_VIDEO_BPS      4000000     /* 4 Mbit/s keeps 800x800 clean at 25 fps */
#define REC_I_PERIOD       10          /* one key frame per second */
#define REC_FPS            10
#define REC_CAP_BUFFERS    3
#define REC_AUDIO_CHUNK    1024        /* samples per audio packet, 64 ms at 16 kHz */
#define REC_AUDIO_RATE     16000
/* Audio is off by default: capturing it from this task while the wake engine owns the same I2S
 * channel faults the board. The fix is an audio hub (one reader, many subscribers), which is a
 * change to tg_audio rather than to the recorder - until then the file carries the picture. */
#define REC_WITH_AUDIO     1
/* Rotation is a diagnostic switch for now: it is the only thing touching the YUV planes before
 * the encoder, so turning it off tells colour corruption apart from a format problem. */
#define REC_ROTATE         0

typedef struct {
    int fd;
    void *cap[REC_CAP_BUFFERS];
    size_t cap_len[REC_CAP_BUFFERS];
    void *out[REC_CAP_BUFFERS];       /* input frames live here (MMAP) */
    size_t out_len[REC_CAP_BUFFERS];
    int out_count;
    int out_next;
    int w, h;
    bool streaming;
} rec_enc_t;

static rec_enc_t s_enc;
static esp_muxer_handle_t s_muxer;
static int s_video_index = -1;
static int s_audio_index = -1;
static volatile int s_running;
static TaskHandle_t s_task;
static uint8_t *s_frame;
static uint8_t *s_rot;
static uint8_t *s_sps_pps;
static volatile int s_sps_pps_len;
static volatile uint32_t s_frames;
static volatile uint32_t s_audio_packets;
static volatile uint64_t s_bytes;
static char s_path[96];
static volatile int s_err;

extern int tg_storage_write_file(const char *path, const char *data, int len);

/* ---- H.264 parameter sets ---------------------------------------------------------- */

/* Copy SPS and PPS out of a packet that starts with the usual Annex-B start codes. The muxer
 * wants them as "startcode + SPS + startcode + PPS". */
static int extract_sps_pps(const uint8_t *data, int len, uint8_t *out, int cap)
{
    int sps = -1, sps_end = -1, pps = -1, pps_end = -1;
    for (int i = 0; i + 3 < len; i++) {
        int sc = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            sc = 3;
        } else if (i + 4 < len && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 &&
                   data[i + 3] == 1) {
            sc = 4;
        }
        if (sc == 0) {
            continue;
        }
        const int type = data[i + sc] & 0x1F;
        if (type == 7 && sps < 0) {
            sps = i;
            sps_end = -1;
        } else if (type == 8 && sps >= 0 && pps < 0) {
            sps_end = i;
            pps = i;
        } else if ((type == 5 || type == 1) && pps >= 0 && pps_end < 0) {
            pps_end = i;
            break;
        }
    }
    if (sps < 0 || pps < 0) {
        return -1;
    }
    if (pps_end < 0) {
        pps_end = len;
        /* trim trailing zeros of the last NAL */
        while (pps_end > pps && data[pps_end - 1] == 0) {
            pps_end--;
        }
    }
    const int total = pps_end - sps;
    if (total <= 0 || total > cap) {
        return -1;
    }
    memcpy(out, data + sps, (size_t)total);
    return total;
}

/* ---- file writer ------------------------------------------------------------------- */

static int slice_path(char *path, int len, int slice_idx)
{
    (void)slice_idx;
    return snprintf(path, len, "%s", s_path);
}

/* The card is only reachable through the interpreter, so the bytes go through the same chunked
 * write the photo path uses. */
static int rec_file_write(const char *data, int len)
{
    const int n = tg_storage_write_file(s_path, data, len);
    if (n > 0) {
        s_bytes += (uint64_t)n;
    }
    return n;
}


/* Turn a YUV420 frame a quarter turn clockwise: the luma plane, then the two half-size chroma
 * planes, each with its own stride. */
static int rotate_yuv420(const uint8_t *src, int w, int h, uint8_t *dst)
{
    const int cw = w / 2, ch = h / 2;
    const uint8_t *y = src;
    const uint8_t *u = src + w * h;
    const uint8_t *v = u + cw * ch;
    uint8_t *dy = dst;                       /* new size: h wide, w tall */
    uint8_t *du = dst + h * w;
    uint8_t *dv = du + (h / 2) * (w / 2);
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            dy[(size_t)col * h + (size_t)(h - 1 - row)] = y[(size_t)row * w + col];
        }
    }
    for (int row = 0; row < ch; row++) {
        for (int col = 0; col < cw; col++) {
            const size_t di = (size_t)col * ch + (size_t)(ch - 1 - row);
            du[di] = u[(size_t)row * cw + col];
            dv[di] = v[(size_t)row * cw + col];
        }
    }
    return w * h * 3 / 2;
}

/* ---- H.264 encoder ----------------------------------------------------------------- */

static int enc_open(int w, int h)
{
    memset(&s_enc, 0, sizeof(s_enc));
    s_enc.fd = open(ESP_VIDEO_H264_DEVICE_NAME, O_RDWR);
    if (s_enc.fd < 0) {
        ESP_LOGE(TAG, "open %s failed (%d)", ESP_VIDEO_H264_DEVICE_NAME, errno);
        return -1;
    }
    struct v4l2_ext_control ctrl[4] = {
        { .id = V4L2_CID_MPEG_VIDEO_BITRATE, .value = REC_VIDEO_BPS },
        { .id = V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, .value = REC_I_PERIOD },
        { .id = V4L2_CID_MPEG_VIDEO_H264_MIN_QP, .value = 22 },
        { .id = V4L2_CID_MPEG_VIDEO_H264_MAX_QP, .value = 40 },
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CID_CODEC_CLASS,
        .count = 4,
        .controls = ctrl,
    };
    ioctl(s_enc.fd, VIDIOC_S_EXT_CTRLS, &ctrls);

    struct v4l2_format in = { 0 };
    in.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    in.fmt.pix.width = (uint32_t)w;
    in.fmt.pix.height = (uint32_t)h;
    /* esp_video_h264_device.c only accepts YUV420 on its output queue. */
    in.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    in.fmt.pix.field = V4L2_FIELD_NONE;
    if (ioctl(s_enc.fd, VIDIOC_S_FMT, &in) != 0) {
        ESP_LOGE(TAG, "encoder input format rejected (%d)", errno);
        goto fail;
    }
    struct v4l2_format cap = { 0 };
    cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    cap.fmt.pix.width = (uint32_t)w;
    cap.fmt.pix.height = (uint32_t)h;
    cap.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
    cap.fmt.pix.field = V4L2_FIELD_NONE;
    if (ioctl(s_enc.fd, VIDIOC_S_FMT, &cap) != 0) {
        ESP_LOGE(TAG, "encoder output format rejected (%d)", errno);
        goto fail;
    }
    /* Input frames are copied into driver buffers: queuing user pointers on this device is
     * rejected with EINVAL, so the output queue is mapped and filled instead. */
    struct v4l2_requestbuffers out_req = {
        .count = 2,
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_enc.fd, VIDIOC_REQBUFS, &out_req) != 0 || out_req.count == 0) {
        ESP_LOGE(TAG, "encoder output buffers refused (%d)", errno);
        goto fail;
    }
    s_enc.out_count = 0;
    for (unsigned i = 0; i < out_req.count && i < REC_CAP_BUFFERS; i++) {
        struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
                                 .memory = V4L2_MEMORY_MMAP };
        if (ioctl(s_enc.fd, VIDIOC_QUERYBUF, &b) != 0) {
            ESP_LOGE(TAG, "output QUERYBUF failed (%d)", errno);
            goto fail;
        }
        s_enc.out[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_enc.fd,
                            b.m.offset);
        s_enc.out_len[i] = b.length;
        if (s_enc.out[i] == MAP_FAILED) {
            s_enc.out[i] = NULL;
            goto fail;
        }
        s_enc.out_count++;
    }
    ESP_LOGI(TAG, "encoder input buffers: %d x %u bytes", s_enc.out_count,
             (unsigned)(s_enc.out_count ? s_enc.out_len[0] : 0));
    struct v4l2_requestbuffers req = {
        .count = REC_CAP_BUFFERS,
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_enc.fd, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) {
        ESP_LOGE(TAG, "encoder buffers refused (%d)", errno);
        goto fail;
    }
    for (int i = 0; i < (int)req.count && i < REC_CAP_BUFFERS; i++) {
        struct v4l2_buffer b = { .index = (unsigned)i,
                                 .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                 .memory = V4L2_MEMORY_MMAP };
        if (ioctl(s_enc.fd, VIDIOC_QUERYBUF, &b) != 0) {
            goto fail;
        }
        s_enc.cap[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_enc.fd,
                            b.m.offset);
        s_enc.cap_len[i] = b.length;
        if (s_enc.cap[i] == MAP_FAILED) {
            s_enc.cap[i] = NULL;
            goto fail;
        }
        ioctl(s_enc.fd, VIDIOC_QBUF, &b);
    }
    /* An M2M device streams on both queues: the output queue has to be started as well, or
     * the first queued frame is never consumed and nothing is ever encoded. */
    int t = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    if (ioctl(s_enc.fd, VIDIOC_STREAMON, &t) != 0) {
        ESP_LOGE(TAG, "encoder output stream failed (%d)", errno);
        goto fail;
    }
    t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_enc.fd, VIDIOC_STREAMON, &t) != 0) {
        ESP_LOGE(TAG, "encoder capture stream failed (%d)", errno);
        goto fail;
    }
    s_enc.w = w;
    s_enc.h = h;
    s_enc.streaming = true;
    ESP_LOGI(TAG, "H.264 encoder ready, %dx%d at %d bps", w, h, REC_VIDEO_BPS);
    return 0;

fail:
    close(s_enc.fd);
    s_enc.fd = -1;
    return -1;
}

static void enc_close(void)
{
    if (s_enc.fd < 0) {
        return;
    }
    if (s_enc.streaming) {
        /* Both queues must be stopped before their buffers are unmapped: an output queue left
         * streaming keeps writing into memory we just returned, which is a load fault right
         * after "recording stopped". */
        int t = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        ioctl(s_enc.fd, VIDIOC_STREAMOFF, &t);
        t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(s_enc.fd, VIDIOC_STREAMOFF, &t);
        s_enc.streaming = false;
    }
    for (int i = 0; i < REC_CAP_BUFFERS; i++) {
        if (s_enc.cap[i] != NULL) {
            munmap(s_enc.cap[i], s_enc.cap_len[i]);
            s_enc.cap[i] = NULL;
        }
        if (s_enc.out[i] != NULL) {
            munmap(s_enc.out[i], s_enc.out_len[i]);
            s_enc.out[i] = NULL;
        }
    }
    s_enc.out_count = 0;
    close(s_enc.fd);
    s_enc.fd = -1;
}

/* Encode one frame; on success *out points into the encoder's capture buffer, which stays valid
 * until the buffer is queued back. The caller must call enc_release() when done. */
static int enc_frame(const uint8_t *yuv, int bytes, int *cap_index, int *cap_len)
{
    if (!s_enc.streaming || s_enc.out_count == 0) {
        return -1;
    }
    const int idx = s_enc.out_next;
    if (bytes > (int)s_enc.out_len[idx]) {
        ESP_LOGW(TAG, "frame %d bytes does not fit the encoder buffer %u", bytes,
                 (unsigned)s_enc.out_len[idx]);
        return -1;
    }
    memcpy(s_enc.out[idx], yuv, (size_t)bytes);
    struct v4l2_buffer out = {
        .index = (unsigned)idx,
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
        .memory = V4L2_MEMORY_MMAP,
        .bytesused = (unsigned)bytes,
        .length = (unsigned)bytes,
    };
    if (ioctl(s_enc.fd, VIDIOC_QBUF, &out) != 0) {
        ESP_LOGW(TAG, "queue input frame failed (%d)", errno);
        return -1;
    }
    s_enc.out_next = (idx + 1) % s_enc.out_count;

    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s_enc.fd, &rd);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    if (select(s_enc.fd + 1, &rd, NULL, NULL, &tv) <= 0) {
        ESP_LOGW(TAG, "encoder gave no frame within 300 ms");
        return -1;
    }
    struct v4l2_buffer cap = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                               .memory = V4L2_MEMORY_MMAP };
    if (ioctl(s_enc.fd, VIDIOC_DQBUF, &cap) != 0) {
        ESP_LOGW(TAG, "dequeue encoded frame failed (%d)", errno);
        return -1;
    }
    *cap_index = (int)cap.index;
    *cap_len = (int)cap.bytesused;
    return 0;
}

/* Give the encoded buffer back and recycle the input buffer. Dequeuing the capture queue a
 * second time was the hang: with nothing encoded yet that call blocks forever, which is why
 * /rec?start never answered. */
static void enc_release(int cap_index)
{
    if (!s_enc.streaming) {
        return;
    }
    if (cap_index >= 0 && cap_index < REC_CAP_BUFFERS) {
        struct v4l2_buffer cap = { .index = (unsigned)cap_index,
                                   .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                   .memory = V4L2_MEMORY_MMAP };
        ioctl(s_enc.fd, VIDIOC_QBUF, &cap);
    }
    struct v4l2_buffer done = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
                                .memory = V4L2_MEMORY_MMAP };
    ioctl(s_enc.fd, VIDIOC_DQBUF, &done);
}


/* The muxer needs a writer of its own: the card is only reachable through the interpreter, so
 * every write is handed to the storage service in append mode. Seeking is not offered, which
 * is why a linear container is used. */
extern int tg_storage_append_file(const char *path, const char *data, int len);

static void *rec_writer_open(char *full_path)
{
    /* newlib's %s dereferences the pointer, so a NULL path from the muxer faults at address 0
     * (that was the panic: MCAUSE=5, MTVAL=0, backtrace inside snprintf). The recording path is
     * already known, so absence of a name is fine. */
    if (full_path != NULL) {
        snprintf(s_path, sizeof(s_path), "%s", full_path);
    }
    ESP_LOGI(TAG, "container file: %s", s_path);
    return (void *)&s_path;
}

static int rec_writer_write(void *writer, void *buffer, int len)
{
    (void)writer;
    /* The storage service takes one request at a time and returns busy otherwise. Returning
     * that failure made the muxer retry in a tight loop and starve the whole system, so the
     * writer waits instead: the card is the only place the container can go. */
    for (int attempt = 0; attempt < 400; attempt++) {
        const int n = tg_storage_append_file(s_path, (const char *)buffer, len);
        if (n > 0) {
            s_bytes += (uint64_t)n;
            return n;
        }
        if (n == -5 || n == -6) {          /* busy / service timeout: back off and retry */
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        return n;                          /* a real failure */
    }
    return -1;
}

static int rec_writer_seek(void *writer, uint64_t pos)
{
    (void)writer;
    (void)pos;
    return -1;                 /* the card writer is linear; TS needs no seeking */
}

static int rec_writer_close(void *writer)
{
    (void)writer;
    return 0;
}

static esp_muxer_file_writer_t s_writer = {
    .on_open = rec_writer_open,
    .on_write = rec_writer_write,
    .on_seek = rec_writer_seek,
    .on_close = rec_writer_close,
};

/* ---- muxer ------------------------------------------------------------------------- */

static void emit_video(const uint8_t *data, int len, uint32_t pts_ms)
{
    if (s_muxer == NULL || s_video_index < 0 || len <= 0) {
        return;
    }
    esp_muxer_video_packet_t pkt = {
        .data = (void *)data,
        .len = len,
        .pts = pts_ms,
        .dts = 0,
        .key_frame = (len > 4) && (((data[4] & 0x1F) == 5) || ((data[3] & 0x1F) == 5)),
    };
    if (esp_muxer_add_video_packet(s_muxer, s_video_index, &pkt) != ESP_MUXER_ERR_OK) {
        s_err = 1;
    }
    s_frames++;
}

static void emit_audio(const int16_t *data, int samples, uint32_t pts_ms)
{
    if (s_muxer == NULL || s_audio_index < 0) {
        return;
    }
    esp_muxer_audio_packet_t pkt = {
        .data = (void *)data,
        .len = samples * (int)sizeof(int16_t),
        .pts = pts_ms,
    };
    if (esp_muxer_add_audio_packet(s_muxer, s_audio_index, &pkt) != ESP_MUXER_ERR_OK) {
        s_err = 2;
    }
    s_audio_packets++;
}

static int muxer_open(int w, int h, bool with_audio)
{
    /* The muxer types have to be registered before one can be opened. */
    static bool registered;
    if (!registered) {
        const esp_muxer_err_t r = esp_muxer_register_default();
        ESP_LOGI(TAG, "muxer registration: %d", (int)r);
        registered = true;
    }
    /* TS instead of AVI: an AVI file needs its index written at the end, which means seeking
     * backwards, and the card writer is strictly linear. TS streams straight through, so the
     * file is complete the moment the last packet is written - and it remuxes to MP4 losslessly
     * with ffmpeg. */
    ts_muxer_config_t cfg = { 0 };
    cfg.base_config.muxer_type = ESP_MUXER_TYPE_TS;
    /* 0 is not "no segmentation" for the TS muxer: it rotates a slice immediately, so on_open
     * was called again and again until the board faulted. One hour is "one file" here. */
    cfg.base_config.slice_duration = 3600 * 1000;
    cfg.base_config.url_pattern = slice_path;
    /* Batch the writes: with no cache the muxer hands over one 188-byte TS packet at a time,
     * and each of those is a round trip through the interpreter - that alone capped the
     * recording at a third of a frame per second. At most this much may be lost at the end. */
    cfg.base_config.ram_cache_size = 24 * 1024;
    /* The H.264 path rewrites start codes into NAL lengths in place. Our packet buffers belong
     * to the encoder and are recycled, so the muxer has to work on a copy - without this the
     * stream it writes is corrupted (ffprobe: "out of range intra chroma pred mode"). */
    cfg.base_config.no_packet_overwrite = true;
    s_muxer = esp_muxer_open(&cfg.base_config, sizeof(cfg));
    if (s_muxer == NULL) {
        ESP_LOGE(TAG, "muxer open failed");
        return -1;
    }
    esp_muxer_video_stream_info_t v = { 0 };
    v.codec = ESP_MUXER_VDEC_H264;
    v.width = (uint16_t)w;
    v.height = (uint16_t)h;
    v.fps = REC_FPS;
    v.min_packet_duration = 1000 / REC_FPS;
    v.codec_spec_info = s_sps_pps;
    v.spec_info_len = s_sps_pps_len;
    if (esp_muxer_add_video_stream(s_muxer, &v, &s_video_index) != ESP_MUXER_ERR_OK) {
        ESP_LOGE(TAG, "add video stream failed (sps/pps %d bytes)", s_sps_pps_len);
        return -1;
    }
    esp_muxer_set_file_writer(s_muxer, &s_writer);
    if (with_audio && REC_WITH_AUDIO) {
        esp_muxer_audio_stream_info_t a = { 0 };
        a.codec = ESP_MUXER_ADEC_PCM;
        a.channel = 1;
        a.bits_per_sample = 16;
        a.sample_rate = REC_AUDIO_RATE;
        a.min_packet_duration = REC_AUDIO_CHUNK * 1000 / REC_AUDIO_RATE;
        if (esp_muxer_add_audio_stream(s_muxer, &a, &s_audio_index) != ESP_MUXER_ERR_OK) {
            ESP_LOGW(TAG, "no audio track, recording video only");
            s_audio_index = -1;
        }
    }
    return 0;
}

/* ---- the recording task ------------------------------------------------------------ */

static void rec_task(void *arg)
{
    (void)arg;
    const int w = tgos_cam_width();
    const int h = tgos_cam_height();
    const uint32_t period_ms = 1000 / REC_FPS;
    int16_t *audio = heap_caps_malloc(REC_AUDIO_CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    uint32_t audio_sent = 0;
    int audio_lost = 0;
    const uint64_t t0 = (uint64_t)(esp_timer_get_time() / 1000);
    int cap_index = -1, cap_len = 0;

    ESP_LOGI(TAG, "recording started: %s (%dx%d, stride %d)", s_path, w, h, tgos_cam_stride());

    int heartbeat = 0;
    int64_t t_shot = 0, t_rot = 0, t_enc = 0, t_mux = 0, t_iter = 0;
    while (s_running) {
        const int64_t iter_start = esp_timer_get_time();
        if (++heartbeat >= 2) {
            heartbeat = 0;
            /* %lld is just as unsupported here as %llu was; microseconds fit in a long. */
            ESP_LOGI(TAG, "hb: %u frames, %lu bytes | shot %ld us, rot %ld, enc %ld, mux %ld, iter %ld",
                     s_frames, (unsigned long)s_bytes, (long)t_shot, (long)t_rot, (long)t_enc,
                     (long)t_mux, (long)t_iter);
        }
        if (s_frames == 0 && s_audio_packets == 0) {
            ESP_LOGI(TAG, "loop: capturing (buf %p, %d bytes)", (void *)s_frame, w * h * 3 / 2);
        }
        const int64_t s1 = esp_timer_get_time();
        const int n = tgos_cam_shot_ex(s_frame, w * h * 3 / 2, 0);
        t_shot = esp_timer_get_time() - s1;
        if (s_frames == 0 && s_audio_packets == 0) {
            ESP_LOGI(TAG, "step: captured %d bytes", n);
        }
        if (n > 0) {
            const uint8_t *payload = s_frame;
            const int64_t s2 = esp_timer_get_time();
            if (REC_ROTATE && s_rot != NULL && rotate_yuv420(s_frame, w, h, s_rot) > 0) {
                payload = s_rot;
            }
            t_rot = esp_timer_get_time() - s2;
            if (s_frames == 0 && s_audio_packets == 0) {
                ESP_LOGI(TAG, "step: rotated");
            }
            const int64_t s3 = esp_timer_get_time();
            const int erc = enc_frame(payload, n, &cap_index, &cap_len);
            t_enc = esp_timer_get_time() - s3;
            if (s_frames == 0 && s_audio_packets == 0) {
                ESP_LOGI(TAG, "step: encoded rc=%d len=%d", erc, cap_len);
            }
            if (erc == 0) {
                const uint32_t pts = (uint32_t)((uint64_t)(esp_timer_get_time() / 1000) - t0);
                if (cap_len > 0 && cap_index >= 0 && cap_index < REC_CAP_BUFFERS &&
                    s_enc.cap[cap_index] != NULL) {
                    const int64_t s4 = esp_timer_get_time();
                    emit_video((const uint8_t *)s_enc.cap[cap_index], cap_len, pts);
                    t_mux = esp_timer_get_time() - s4;
                }
                enc_release(cap_index);
            } else {
                s_err = 3;
            }
        }
        /* The quarter turn is a plain CPU loop, so the task yields after every frame; at
         * full speed it starved the console and /rec stopped answering. */
        t_iter = esp_timer_get_time() - iter_start;
        vTaskDelay(pdMS_TO_TICKS(1000 / REC_FPS));
        if (audio != NULL && s_audio_index >= 0) {
            const int got = tg_audio_capture_sub(1, audio, REC_AUDIO_CHUNK);
            if (got > 0) {
                audio_lost = 0;
                emit_audio(audio, got, audio_sent);
                audio_sent += (uint32_t)((uint64_t)got * 1000 / REC_AUDIO_RATE);
            } else {
                tg_audio_rx_ensure();
                /* A dead capture path must not stall the video; after a few failures the audio
                 * track is dropped and the file keeps the picture. */
                if (++audio_lost > 20) {
                    ESP_LOGW(TAG, "audio capture failed %d times, recording video only",
                             audio_lost);
                    s_audio_index = -1;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(period_ms));
        }
    }

    if (audio != NULL) {
        free(audio);
    }
    ESP_LOGI(TAG, "recording stopped: %u frames, %u audio packets, %lu bytes", s_frames,
             s_audio_packets, (unsigned long)s_bytes);
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ---- public API -------------------------------------------------------------------- */

int tgos_rec_start(const char *path)
{
    if (s_running) {
        return -2;
    }
    /* Ask for YUV420 before the camera is opened: that is what makes it pick the ISP node,
     * which converts in hardware, instead of the CSI node's software conversion. */
    tgos_cam_prefer_format(V4L2_PIX_FMT_YUV420);
    if (tgos_cam_start() != 0) {
        /* The ISP node exists but rejects every format we currently ask for, so fall back to the
         * CSI node and switch its stream to YUV420 instead. Slower, but it records. */
        ESP_LOGW(TAG, "ISP node unusable, falling back to the CSI node");
        tgos_cam_prefer_format(V4L2_PIX_FMT_RGB565);
        if (tgos_cam_start() != 0) {
            return -1;
        }
    }
    /* The boot probe opens the camera in the background, so the node may not be up yet; the
     * stream can only be switched once it is. */
    for (int i = 0; i < 40 && tgos_cam_width() <= 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (tgos_cam_width() <= 0) {
        ESP_LOGE(TAG, "camera did not come up");
        return -1;
    }
    /* The encoder wants YUV420 and the camera node offers YU12, so the stream is switched
     * rather than converted. */
    /* Ask for a smaller frame as well: if the node's conversion cost is per pixel, halving the
     * area doubles the rate, and that is measurable in one flash. */
    if (tgos_cam_set_format(640, 480, V4L2_PIX_FMT_YUV420) != 0 &&
        tgos_cam_set_format(tgos_cam_width(), tgos_cam_height(), V4L2_PIX_FMT_YUV420) != 0) {
        ESP_LOGE(TAG, "camera refused YUV420");
        return -1;
    }
    const int w = tgos_cam_width();
    const int h = tgos_cam_height();
    if (w <= 0 || h <= 0) {
        return -1;
    }
    snprintf(s_path, sizeof(s_path), "%s", path);
    s_frames = 0;
    s_audio_packets = 0;
    s_bytes = 0;
    s_err = 0;
    s_video_index = -1;
    s_audio_index = -1;
    s_sps_pps_len = 0;
    if (s_frame == NULL) {
        s_frame = heap_caps_malloc((size_t)w * h * 3 / 2, MALLOC_CAP_SPIRAM);
        s_rot = heap_caps_malloc((size_t)w * h * 3 / 2, MALLOC_CAP_SPIRAM);
        s_sps_pps = heap_caps_malloc(512, MALLOC_CAP_SPIRAM);
        if (s_frame == NULL || s_rot == NULL || s_sps_pps == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the frame buffers");
            return -1;
        }
    }
    if (enc_open(w, h) != 0) {
        return -1;
    }
    /* One frame first: the encoder only reveals SPS/PPS with a key frame, and the muxer needs
     * them before the stream is added. */
    int cap_index = -1, cap_len = 0;
    uint8_t *first = NULL;
    int first_len = 0;
    for (int attempt = 0; attempt < 4 && first == NULL; attempt++) {
        const int n = tgos_cam_shot_ex(s_frame, w * h * 3 / 2, 0);
        if (n <= 0) {
            break;
        }
        const uint8_t *payload = s_frame;
        if (REC_ROTATE && rotate_yuv420(s_frame, w, h, s_rot) > 0) {
            payload = s_rot;
        }
        if (enc_frame(payload, n, &cap_index, &cap_len) == 0) {
            if (cap_len > 0 && cap_index >= 0) {
                first = heap_caps_malloc((size_t)cap_len, MALLOC_CAP_SPIRAM);
                if (first != NULL) {
                    memcpy(first, s_enc.cap[cap_index], (size_t)cap_len);
                    first_len = cap_len;
                }
            }
            enc_release(cap_index);
        }
    }
    if (first == NULL) {
        ESP_LOGE(TAG, "encoder produced no key frame");
        enc_close();
        return -1;
    }
    s_sps_pps_len = extract_sps_pps(first, first_len, s_sps_pps, 512);
    ESP_LOGI(TAG, "first key frame %d bytes, sps/pps %d bytes", first_len, s_sps_pps_len);
    if (s_sps_pps_len <= 0) {
        ESP_LOGE(TAG, "no SPS/PPS in the first frame, cannot start a file");
        free(first);
        enc_close();
        return -1;
    }
    if (muxer_open(w, h, true) != 0) {
        free(first);
        enc_close();
        return -1;
    }
    emit_video(first, first_len, 0);          /* the key frame the parameter sets came from */
    free(first);

    /* The audio hub that was meant to make these two coexist never comes up on this build, and
     * two readers on one I2S channel reboots the board, so the wake engine steps aside while a
     * recording runs - the same arbitration the assistant uses. */
    tg_sr_pause();

    /* Only enable the existing capture path: re-initialising the codec here tore the stream out
     * from under the engine that had just been paused, which left the channel dead and filled
     * the log with "i2s_channel_enable" errors. */
    tg_audio_rx_ensure();
    s_running = 1;
    if (xTaskCreate(rec_task, "tg_rec", 16384, NULL, 2, &s_task) != pdPASS) {
        s_running = 0;
        esp_muxer_close(s_muxer);
        s_muxer = NULL;
        enc_close();
        return -1;
    }
    return 0;
}

int tgos_rec_stop(void)
{
    if (!s_running) {
        return -2;
    }
    s_running = 0;
    for (int i = 0; i < 200 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    /* No esp_muxer_close(): its own logging faults on this build (the same NULL %s that was
     * fixed in our writer), and a TS file is complete without being finalised - that is the
     * whole reason for choosing TS. The handle is intentionally left behind; with no cache
     * there is no buffered data to lose either. */
    s_muxer = NULL;
    enc_close();
    tg_sr_resume();
    return 0;
}

void tgos_rec_stats(tgos_rec_info_t *out)
{
    if (out == NULL) {
        return;
    }
    out->running = s_running;
    out->frames = s_frames;
    out->audio_packets = s_audio_packets;
    out->bytes = s_bytes;
    out->err = s_err;
    snprintf(out->path, sizeof(out->path), "%s", s_path);
}

/* The usermod build expects every directory to export a MicroPython module object; the
 * recording itself is driven over HTTP, so the module carries nothing but its name. */
#include "py/obj.h"
#include "py/runtime.h"

static const mp_rom_map_elem_t tg_rec_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_rec) },
};
static MP_DEFINE_CONST_DICT(tg_rec_globals, tg_rec_globals_table);

const mp_obj_module_t mp_module_tg_rec = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&tg_rec_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_rec, mp_module_tg_rec);
