/* TGOS vision helper: turn what the camera sees into something the model can look at.
 *
 * The pipeline is capture, quarter turn (the sensor sits sideways), downscale, JPEG, and
 * optionally base64 for a data URL. Everything happens in C on PSRAM buffers, because the
 * interpreter must not be involved in the capture path.
 *
 * The JPEG encoder is esp_new_jpeg, which accepts the board's RGB565 little-endian frames
 * directly - no colour conversion in this file.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "esp_jpeg_enc.h"

#include "tg_vision.h"
#include "../tg_cam/tg_cam.h"

static const char *TAG = "tg_vision";

static uint8_t *s_raw;         /* one frame as the sensor delivers it */
static uint8_t *s_rot;         /* the same frame after the quarter turn */
static int s_raw_w, s_raw_h;

/* Nearest-neighbour downscale into a fresh RGB565 buffer. The camera cannot deliver a smaller
 * frame (the driver only offers its native modes), so the reduction happens here. */
static int downscale(const uint8_t *src, int w, int h, int target, uint8_t **out)
{
    int tw = target;
    int th = (h * target) / w;
    if (th <= 0) {
        return -1;
    }
    if (th > target) {                 /* keep the long side at target */
        th = target;
        tw = (w * target) / h;
    }
    tw &= ~1;                          /* even sizes keep the JPEG subsampling happy */
    th &= ~1;
    if (tw < 16 || th < 16) {
        return -1;
    }
    const size_t bytes = (size_t)tw * th * 2;
    uint8_t *dst = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (dst == NULL) {
        return -1;
    }
    uint16_t *d = (uint16_t *)dst;
    const uint16_t *s = (const uint16_t *)src;
    for (int y = 0; y < th; y++) {
        const int sy = (y * h) / th;
        for (int x = 0; x < tw; x++) {
            const int sx = (x * w) / tw;
            d[y * tw + x] = s[sy * w + sx];
        }
    }
    *out = dst;
    return tw;                         /* height is tw * h / w only when not clamped, so the
                                        * caller gets the width and recomputes via the pair */
}

int tg_vision_capture(int *w_out, int *h_out)
{
    if (tgos_cam_start() != 0) {
        ESP_LOGW(TAG, "camera not available");
        return -1;
    }
    const int w = tgos_cam_width();
    const int h = tgos_cam_height();
    if (w <= 0 || h <= 0) {
        return -1;
    }
    if (s_raw == NULL || s_raw_w != w || s_raw_h != h) {
        if (s_raw != NULL) {
            heap_caps_free(s_raw);
            heap_caps_free(s_rot);
        }
        s_raw = heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM);
        s_rot = heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM);
        s_raw_w = w;
        s_raw_h = h;
        if (s_raw == NULL || s_rot == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the frame buffers");
            s_raw_w = s_raw_h = 0;
            return -1;
        }
    }
    const int got = tgos_cam_shot(s_raw, w * h * 2);
    if (got <= 0) {
        ESP_LOGW(TAG, "capture failed (%d)", got);
        return -1;
    }
    if (tgos_cam_rotate90cw(s_raw, w, h, s_rot) <= 0) {
        ESP_LOGW(TAG, "rotate failed");
        return -1;
    }
    if (w_out != NULL) {
        *w_out = h;                    /* after the quarter turn the sides swap */
    }
    if (h_out != NULL) {
        *h_out = w;
    }
    return 0;
}

int tg_vision_jpeg(int max_side, int quality, uint8_t **out, int *out_w, int *out_h)
{
    if (out == NULL) {
        return -1;
    }
    *out = NULL;
    int w = 0, h = 0;
    if (tg_vision_capture(&w, &h) != 0) {
        return -1;
    }
    if (max_side <= 0) {
        max_side = 320;
    }
    uint8_t *small = NULL;
    const int tw = downscale(s_rot, w, h, max_side, &small);
    if (tw <= 0) {
        return -1;
    }
    const int th = (h * max_side) / w <= max_side ? (h * max_side) / w : max_side;
    const int even_h = th & ~1;

    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = tw;
    cfg.height = even_h;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.subsampling = JPEG_SUBSAMPLE_420;
    cfg.quality = (uint8_t)(quality > 0 && quality <= 100 ? quality : 80);
    cfg.rotate = JPEG_ROTATE_0D;
    cfg.task_enable = false;

    jpeg_enc_handle_t enc = NULL;
    jpeg_error_t rc = jpeg_enc_open(&cfg, &enc);
    if (rc != JPEG_ERR_OK || enc == NULL) {
        ESP_LOGE(TAG, "jpeg_enc_open failed (%d)", (int)rc);
        heap_caps_free(small);
        return -1;
    }
    /* Worst case is close to the raw size; a quarter of it is plenty at quality 80 and leaves
     * room if the frame is busy. */
    const int cap = (tw * even_h * 2) / 2 + 4096;
    uint8_t *jpg = heap_caps_malloc((size_t)cap, MALLOC_CAP_SPIRAM);
    if (jpg == NULL) {
        jpeg_enc_close(enc);
        heap_caps_free(small);
        return -1;
    }
    int out_len = 0;
    rc = jpeg_enc_process(enc, small, tw * even_h * 2, jpg, cap, &out_len);
    jpeg_enc_close(enc);
    heap_caps_free(small);
    if (rc != JPEG_ERR_OK || out_len <= 0) {
        ESP_LOGE(TAG, "jpeg_enc_process failed (%d)", (int)rc);
        heap_caps_free(jpg);
        return -1;
    }
    ESP_LOGI(TAG, "jpeg %dx%d q%d -> %d bytes", tw, even_h, cfg.quality, out_len);
    *out = jpg;
    if (out_w != NULL) {
        *out_w = tw;
    }
    if (out_h != NULL) {
        *out_h = even_h;
    }
    return out_len;
}

int tg_vision_base64(const uint8_t *data, int len, char **out)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (out == NULL || data == NULL || len <= 0) {
        return -1;
    }
    *out = NULL;
    const int chars = ((len + 2) / 3) * 4;
    char *dst = heap_caps_malloc((size_t)chars + 1, MALLOC_CAP_SPIRAM);
    if (dst == NULL) {
        return -1;
    }
    int o = 0;
    for (int i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        dst[o++] = tbl[(v >> 18) & 0x3F];
        dst[o++] = tbl[(v >> 12) & 0x3F];
        dst[o++] = (i + 1 < len) ? tbl[(v >> 6) & 0x3F] : '=';
        dst[o++] = (i + 2 < len) ? tbl[v & 0x3F] : '=';
    }
    dst[o] = 0;
    *out = dst;
    return o;
}

/* The usermod build expects a module object per directory; the vision helpers are called from
 * C, so this carries only its name. */
#include "py/obj.h"
#include "py/runtime.h"

static const mp_rom_map_elem_t tg_vision_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_vision) },
};
static MP_DEFINE_CONST_DICT(tg_vision_globals, tg_vision_globals_table);

const mp_obj_module_t mp_module_tg_vision = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&tg_vision_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_vision, mp_module_tg_vision);
