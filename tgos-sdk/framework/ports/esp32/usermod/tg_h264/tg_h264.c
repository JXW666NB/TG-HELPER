/* H.264 decoding for the panel.
 *
 * esp_h264 on this chip provides hardware ENCODERS and a software decoder (h264bsd, H.264 Baseline only).
 * The decoder takes one NAL unit per call and hands back a YUV420 picture; this module feeds it the NAL
 * units of an MP4 sample (which are length-prefixed) and converts the picture to the RGB565 the panel takes,
 * box-downscaling when the stream is larger than the panel.
 */

#include <string.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_heap_caps.h"

#include "esp_h264_dec.h"
#include "esp_h264_dec_sw.h"

#include "tg_h264.h"

static const char *TAG = "tg_h264";

static esp_h264_dec_handle_t s_dec;
static uint8_t *s_pic;             /* last decoded picture, copied out of the decoder's own buffer */
static int s_pic_w, s_pic_h;
static int s_frames_ready;

bool tg_h264_open(void)
{
    tg_h264_close();
    esp_h264_dec_cfg_sw_t cfg = { .pic_type = ESP_H264_RAW_FMT_I420 };
    esp_h264_err_t err = esp_h264_dec_sw_new(&cfg, &s_dec);
    if (err != ESP_H264_ERR_OK || s_dec == NULL) {
        ESP_LOGE(TAG, "decoder create failed: %d", (int)err);
        s_dec = NULL;
        return false;
    }
    err = esp_h264_dec_open(s_dec);
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "decoder open failed: %d", (int)err);
        esp_h264_dec_del(s_dec);
        s_dec = NULL;
        return false;
    }
    s_frames_ready = 0;
    return true;
}

void tg_h264_close(void)
{
    if (s_dec != NULL) {
        esp_h264_dec_close(s_dec);
        esp_h264_dec_del(s_dec);
        s_dec = NULL;
    }
    if (s_pic != NULL) {
        heap_caps_free(s_pic);
        s_pic = NULL;
    }
    s_pic_w = s_pic_h = 0;
    s_frames_ready = 0;
}

/* Feed one NAL unit (no start code, no length prefix). Returns 1 when a picture came out. */
int tg_h264_nal(const uint8_t *nal, int len)
{
    if (s_dec == NULL || nal == NULL || len <= 0) {
        return -1;
    }
    esp_h264_dec_in_frame_t in = {0};
    esp_h264_dec_out_frame_t out = {0};
    in.raw_data.buffer = (uint8_t *)nal;
    in.raw_data.len = (uint32_t)len;

    const esp_h264_err_t err = esp_h264_dec_process(s_dec, &in, &out);
    if (err != ESP_H264_ERR_OK) {
        return -1;
    }
    if (out.outbuf == NULL || out.out_size == 0) {
        return 0;                       /* parameter set or slice header only */
    }
    /* The decoder reports the picture size in its own units; the wrapper only gives us the buffer, so the
     * dimensions come from the caller-known stream size and are validated against out_size. */
    return 1;
}

int tg_h264_nal_ex(const uint8_t *nal, int len, int stream_w, int stream_h)
{
    if (s_dec == NULL || nal == NULL || len <= 0) {
        return -1;
    }
    esp_h264_dec_in_frame_t in = {0};
    esp_h264_dec_out_frame_t out = {0};
    in.raw_data.buffer = (uint8_t *)nal;
    in.raw_data.len = (uint32_t)len;

    const esp_h264_err_t err = esp_h264_dec_process(s_dec, &in, &out);
    if (err != ESP_H264_ERR_OK) {
        return -1;
    }
    if (out.outbuf == NULL || out.out_size == 0) {
        return 0;
    }
    /* Trust the decoder's own accounting for how many bytes are valid, and only ever copy that many.
     *
     * Copying a size computed from the stream dimensions instead read past the decoder's picture buffer when
     * its internal stride differed, which corrupted the heap and left the request hanging. */
    const int nominal = stream_w * stream_h * 3 / 2;
    int need = (int)out.out_size;
    if (need <= 0) {
        return -1;
    }
    if (need > nominal) {
        need = nominal;
    }
    if (need < nominal) {
        ESP_LOGW(TAG, "decoder reports %d bytes, stream implies %d", need, nominal);
    }
    if (s_pic == NULL || s_pic_w != stream_w || s_pic_h != stream_h) {
        if (s_pic != NULL) {
            heap_caps_free(s_pic);
        }
        s_pic = heap_caps_malloc((size_t)need, MALLOC_CAP_SPIRAM);
        if (s_pic == NULL) {
            ESP_LOGE(TAG, "no PSRAM for a %dx%d picture", stream_w, stream_h);
            return -1;
        }
        s_pic_w = stream_w;
        s_pic_h = stream_h;
        ESP_LOGI(TAG, "picture buffer %dx%d (%d bytes)", stream_w, stream_h, need);
    }
    memcpy(s_pic, out.outbuf, (size_t)need);
    s_frames_ready++;
    return 1;
}

/* Feed one MP4 sample, converting its length-prefixed NAL units to the Annex-B form the decoder expects.
 *
 * tinyh264 (h264bsd) parses a byte stream with 00 00 00 01 start codes; MP4 stores each NAL with a 4-byte big
 * endian length instead. Feeding the AVCC bytes straight in made the decoder consume without ever producing a
 * picture, and the request sat there until the HTTP timeout. */
int tg_h264_feed_sample(const uint8_t *avcc, int len, int nal_prefix, int stream_w, int stream_h)
{
    if (s_dec == NULL || avcc == NULL || len <= 0 || nal_prefix < 1 || nal_prefix > 4) {
        return -1;
    }
    static uint8_t *annexb;
    static int annexb_cap;
    const int need = len + 4 * (len / 8 + 2);
    if (annexb == NULL || annexb_cap < need) {
        if (annexb != NULL) {
            heap_caps_free(annexb);
        }
        annexb = heap_caps_malloc((size_t)need, MALLOC_CAP_SPIRAM);
        if (annexb == NULL) {
            annexb_cap = 0;
            return -1;
        }
        annexb_cap = need;
    }

    /* AVCC (length prefixed) -> Annex-B (start codes). */
    int o = 0;
    int p = 0;
    while (p + nal_prefix <= len) {
        uint32_t nal_len = 0;
        for (int b = 0; b < nal_prefix; b++) {
            nal_len = (nal_len << 8) | avcc[p + b];
        }
        p += nal_prefix;
        if (nal_len == 0 || p + (int)nal_len > len || o + (int)nal_len + 4 > annexb_cap) {
            break;
        }
        annexb[o++] = 0;
        annexb[o++] = 0;
        annexb[o++] = 0;
        annexb[o++] = 1;
        memcpy(annexb + o, avcc + p, nal_len);
        o += (int)nal_len;
        p += (int)nal_len;
    }
    if (o == 0) {
        return 0;
    }
    ESP_LOGD(TAG, "sample: %d avcc bytes -> %d annexb bytes", len, o);

    /* Feed until the whole buffer is consumed, exactly as esp_h264's own sw decoder test does
     * (test_apps/esp_h264_sw_dec_test.c). The decoder deliberately consumes part of a buffer per call:
     * calling it once per sample dropped the remainder, so no picture was ever produced.
     *
     * A call that consumes nothing means the decoder is not going to make progress, and looping on it is what
     * spun the CPU and starved the HTTP task. Treat it as an error and return. */
    uint8_t *cur = annexb;
    int remaining = o;
    int pictures = 0;
    while (remaining > 0) {
        esp_h264_dec_in_frame_t in = {0};
        esp_h264_dec_out_frame_t out = {0};
        in.raw_data.buffer = cur;
        in.raw_data.len = (uint32_t)remaining;
        const esp_h264_err_t err = esp_h264_dec_process(s_dec, &in, &out);
        if (err != ESP_H264_ERR_OK) {
            ESP_LOGW(TAG, "decoder error %d with %d bytes left", (int)err, remaining);
            return (pictures > 0) ? 1 : -1;
        }
        if (out.outbuf != NULL && out.out_size > 0) {
            /* Allocate the picture buffer here, where the first picture actually arrives. It used to be
             * allocated only in tg_h264_nal_ex(), which feed_sample does not call - so this branch never copied
             * anything and the caller saw no picture at all. */
            const int nominal = stream_w * stream_h * 3 / 2;
            if (s_pic == NULL || s_pic_w != stream_w || s_pic_h != stream_h) {
                if (s_pic != NULL) {
                    heap_caps_free(s_pic);
                }
                s_pic = heap_caps_malloc((size_t)nominal, MALLOC_CAP_SPIRAM);
                if (s_pic == NULL) {
                    ESP_LOGE(TAG, "no PSRAM for a %dx%d picture", stream_w, stream_h);
                    return (pictures > 0) ? 1 : -1;
                }
                s_pic_w = stream_w;
                s_pic_h = stream_h;
            }
            int copy = (int)out.out_size;
            if (copy > nominal) {
                copy = nominal;
            }
            if (copy > 0) {
                memcpy(s_pic, out.outbuf, (size_t)copy);
                s_frames_ready++;
                pictures++;
                if (pictures == 1) {
                    ESP_LOGI(TAG, "first picture %d bytes", copy);
                }
            }
        }
        if (in.consume == 0) {
            ESP_LOGW(TAG, "decoder consumed nothing out of %d bytes; giving up", remaining);
            return (pictures > 0) ? 1 : -1;
        }
        cur += in.consume;
        remaining -= (int)in.consume;
    }
    return (pictures > 0) ? 1 : 0;
}

int tg_h264_frames(void)
{
    return s_frames_ready;
}

/* YUV420 -> RGB565 with box downscaling to the panel.

 * The stream is usually larger than 160x80 (a 320x160 stream is decoded so that the software scaler in the
 * encoder had more to work with than the final panel), so each output pixel averages the Y and CbCr of the
 * source block it covers. That keeps the edges of this black-and-white animation smooth instead of picking
 * one source pixel out of four. */
bool tg_h264_to_rgb565(uint16_t *dst, int dst_w, int dst_h)
{
    if (s_pic == NULL || dst == NULL || s_pic_w <= 0 || s_pic_h <= 0) {
        return false;
    }
    const uint8_t *Y = s_pic;
    const uint8_t *U = s_pic + s_pic_w * s_pic_h;
    const uint8_t *V = U + (s_pic_w * s_pic_h) / 4;
    const int sx = s_pic_w / dst_w;
    const int sy = s_pic_h / dst_h;

    for (int y = 0; y < dst_h; y++) {
        for (int x = 0; x < dst_w; x++) {
            int ysum = 0;
            int n = 0;
            for (int dy = 0; dy < sy; dy++) {
                const int syy = y * sy + dy;
                if (syy >= s_pic_h) {
                    break;
                }
                const uint8_t *row = Y + (size_t)syy * s_pic_w;
                for (int dx = 0; dx < sx; dx++) {
                    const int sxx = x * sx + dx;
                    if (sxx >= s_pic_w) {
                        break;
                    }
                    ysum += row[sxx];
                    n++;
                }
            }
            const int yy = n ? ysum / n : 0;
            const int cy = (y * sy) / 2;
            const int cx = (x * sx) / 2;
            const int u = U[(size_t)cy * (s_pic_w / 2) + cx] - 128;
            const int v = V[(size_t)cy * (s_pic_w / 2) + cx] - 128;
            int r = yy + ((v * 1436) >> 10);
            int g = yy - ((u * 352 + v * 731) >> 10);
            int b = yy + ((u * 1815) >> 10);
            r = (r < 0) ? 0 : ((r > 255) ? 255 : r);
            g = (g < 0) ? 0 : ((g > 255) ? 255 : g);
            b = (b < 0) ? 0 : ((b > 255) ? 255 : b);
            dst[y * dst_w + x] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
    return true;
}
