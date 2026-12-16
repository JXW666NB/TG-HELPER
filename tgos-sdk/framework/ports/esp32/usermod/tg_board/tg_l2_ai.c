/*
 * tg_l2_ai - the lamp's on-device agent (button triggered).
 *
 * One conversation turn is:  record -> ASR -> chat with tools (multi-round tool calls) -> TTS -> play.
 * Everything runs on the lamp and talks to DeepSeek directly, exactly like the glasses do:
 *
 *   POST /v1/tools/asr        multipart WAV  -> {"text": ...}
 *   POST /v1/chat/completions OpenAI-compatible chat with tool_calls
 *   POST /v1/tools/tts        {"text","voice_id","format"} -> PCM/WAV bytes
 *
 * Tools exposed to the model:
 *   lamp_control  power / brightness / angle / colour   (drives tg_l2_lamp)
 *   pc_delegate   hands a task to the PC (TG Home agent endpoint)
 *
 * Credentials live in NVS namespace "tgos_ai" (key, voice, model, base), same as the glasses: no key is compiled in.
 *
 * Part of TGOS (MicroPython usermod) for the ESP32-S3 lamp board.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "esp_log.h"
#include "esp_tls.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "tg_l2_ai.h"
#include "tg_l2_audio.h"
#include "tg_l2_lamp.h"
#include "tg_l2_ui.h"
#include "tg_l2_music.h"
#include "tg_ai_ca.h"
#include "mbedtls/platform.h"
#include "esp_timer.h"
#include <sys/time.h>
#include <time.h>

static const char *TAG = "tg_ai";

#define AI_HOST_DEFAULT "api.deepseek.com"
#define AI_VOICE_DEFAULT "stella"
#define AI_MODEL_DEFAULT "deepseek-flash"
#define PC_HOST_DEFAULT "192.168.137.1"
#define PC_PORT_DEFAULT 5002
#define REC_RATE 16000
#define PLAY_RATE 32000   /* I2S output rate (music/TTS/boot tone) */
#define REC_MAX_SAMPLES (REC_RATE * 6)
#define CHAT_ROUNDS_MAX 8

static char s_key[128];
static int16_t *s_last_pcm;     /* 最近一次录音，供 /wav 导出 */
static int s_last_samples;
static cJSON *s_hist;   /* 跨轮保留的对话历史（再次进入助手可接着聊） */
static int s_rec_sec = 5;
static char s_host[64];
static char s_voice[64];
static char s_model[64];
static char s_pc_host[32];
static int s_pc_port;


/* Reads a NVS entry written either by nvs_set_str or by MicroPython's set_blob (blob type). */
static bool nvs_read_text(nvs_handle_t h, const char *name, char *out, size_t cap)
{
    size_t n = cap;
    esp_err_t err = nvs_get_str(h, name, out, &n);
    if (err != ESP_OK) {
        n = cap;
        err = nvs_get_blob(h, name, out, &n);
        if (err == ESP_OK) {
            if (n >= cap) {
                n = cap - 1;
            }
            out[n] = 0;
        }
    }
    if (err != ESP_OK) {
        out[0] = 0;
        return false;
    }
    return out[0] != 0;
}

static bool load_config(void)
{
    nvs_handle_t h;
    size_t n;
    s_host[0] = 0;
    s_key[0] = 0;
    snprintf(s_voice, sizeof(s_voice), "%s", AI_VOICE_DEFAULT);
    snprintf(s_model, sizeof(s_model), "%s", AI_MODEL_DEFAULT);
    snprintf(s_pc_host, sizeof(s_pc_host), "%s", PC_HOST_DEFAULT);
    s_pc_port = PC_PORT_DEFAULT;

    if (nvs_open("tgos_ai", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS namespace tgos_ai missing: set key/voice/model from the REPL");
        return false;
    }
    /* MicroPython's esp32.NVS only writes blobs, while plain C code often writes strings: accept both. */
    if (!nvs_read_text(h, "key", s_key, sizeof(s_key))) {
        s_key[0] = 0;
    }
    if (!nvs_read_text(h, "voice", s_voice, sizeof(s_voice))) {
        snprintf(s_voice, sizeof(s_voice), "%s", AI_VOICE_DEFAULT);
    }
    if (!nvs_read_text(h, "model", s_model, sizeof(s_model))) {
        snprintf(s_model, sizeof(s_model), "%s", AI_MODEL_DEFAULT);
    }
    nvs_read_text(h, "base", s_host, sizeof(s_host));
    nvs_read_text(h, "pc", s_pc_host, sizeof(s_pc_host));
    int32_t port = 0;
    if (nvs_get_i32(h, "pc_port", &port) == ESP_OK && port > 0) {
        s_pc_port = (int)port;
    }
    nvs_close(h);
    if (s_host[0] == 0) {
        snprintf(s_host, sizeof(s_host), "%s", AI_HOST_DEFAULT);
    }
    ESP_LOGI(TAG, "config: host=%s key=%s model=%s voice=%s", s_host, s_key[0] ? "present" : "MISSING",
             s_model, s_voice);
    return s_key[0] != 0;
}

/* ------------------------------------------------------------------ HTTP/TLS */

typedef struct {
    esp_tls_t *tls;
} conn_t;

static mbedtls_time_t tgos_mbedtls_time(mbedtls_time_t *out)
{
    const mbedtls_time_t t = (mbedtls_time_t)time(NULL);
    if (out != NULL) {
        *out = t;
    }
    return t;
}

static bool conn_open(conn_t *c)
{
    static bool s_time_hooked;
    if (!s_time_hooked) {
        mbedtls_platform_set_time(tgos_mbedtls_time);
        s_time_hooked = true;
    }
    /* 内置 api.deepseek.com 的证书链（TrustAsia 中间 CA + DigiCert 根），做完整校验。 */
    esp_tls_cfg_t cfg = {
        .cacert_buf = (const unsigned char *)TG_AI_CA_PEM,
        .cacert_bytes = (unsigned int)strlen(TG_AI_CA_PEM) + 1,
        .timeout_ms = 20000,
    };
    c->tls = esp_tls_init();
    if (c->tls == NULL) {
        ESP_LOGE(TAG, "tls init failed");
        return false;
    }
    int64_t t_tls = esp_timer_get_time();
    ESP_LOGI(TAG, "tls: connecting to %s (embedded CA) time=%ld", s_host, (long)time(NULL));
    if (esp_tls_conn_new_sync(s_host, (int)strlen(s_host), 443, &cfg, c->tls) != 1) {
        ESP_LOGE(TAG, "tls connect failed after %d ms", (int)((esp_timer_get_time() - t_tls) / 1000));
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
        return false;
    }
    ESP_LOGI(TAG, "tls: connected in %d ms", (int)((esp_timer_get_time() - t_tls) / 1000));
    return true;
}

static void conn_close(conn_t *c)
{
    if (c->tls != NULL) {
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
    }
}

static bool conn_write_all(conn_t *c, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0) {
        const ssize_t w = esp_tls_conn_write(c->tls, p, len);
        if (w <= 0) {
            return false;
        }
        p += w;
        len -= (size_t)w;
    }
    return true;
}

static int conn_write_str(conn_t *c, const char *s)
{
    return conn_write_all(c, s, strlen(s)) ? 0 : -1;
}

/* Reads until the socket closes; returns bytes kept in buf (NUL terminated), and the HTTP status. */
static int conn_read_all(conn_t *c, char **out, int *status_out)
{
    size_t cap = 8192, len = 0;
    char *buf = (char *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return -1;
    }
    while (true) {
        if (len + 2048 >= cap) {
            size_t ncap = cap * 2;
            char *nb = (char *)heap_caps_realloc(buf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (nb == NULL) {
                break;
            }
            buf = nb;
            cap = ncap;
        }
        const ssize_t r = esp_tls_conn_read(c->tls, buf + len, cap - len - 1);
        if (r == 0) {
            break;
        }
        if (r < 0) {
            if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
                continue;
            }
            break;
        }
        len += (size_t)r;
    }
    buf[len] = 0;
    *out = buf;
    int status = 0;
    if (len > 12 && strncmp(buf, "HTTP/1.", 7) == 0) {
        status = atoi(strchr(buf, ' ') ? strchr(buf, ' ') + 1 : "0");
    }
    if (status_out != NULL) {
        *status_out = status;
    }
    return (int)len;
}

/* Splits "HTTP/1.1 200 OK\r\n...\r\n\r\n" from the payload; decodes chunked bodies when needed. */
/* 返回 body 指针；body_len 输出实际字节数（二进制 WAV 不能用 strlen 量）。 */
static char *http_body_len(char *resp, size_t raw_len, int *status, bool *chunked, size_t *body_len)
{
    char *p = strstr(resp, "\r\n\r\n");
    if (!p) {
        if (status) {
            *status = 0;
        }
        if (body_len) {
            *body_len = 0;
        }
        return NULL;
    }
    if (status) {
        *status = 0;
        const char *sp = strchr(resp, ' ');
        if (sp) {
            *status = atoi(sp + 1);
        }
    }
    char *body = p + 4;
    size_t avail = (raw_len > (size_t)(body - resp)) ? (raw_len - (size_t)(body - resp)) : 0;
    /* Content-Length 更可靠（二进制 body 中间有 0 字节） */
    const char *cl = NULL;
    for (char *q = resp; q < body; q++) {
        if (strncasecmp(q, "content-length:", 15) == 0) {
            cl = q + 15;
            break;
        }
    }
    if (cl != NULL) {
        const long want = atol(cl);
        if (want > 0) {
            avail = (size_t)want;
        }
    }
    const char *te = NULL;
    for (char *q = resp; q < body; q++) {
        if (strncasecmp(q, "transfer-encoding:", 18) == 0) {
            te = q + 18;
            break;
        }
    }
    if (chunked) {
        *chunked = (te != NULL && strncasecmp(te, " chunked", 8) == 0);
    }
    if (body_len != NULL) {
        *body_len = avail;
    }
    return body;
}

static char *http_body(char *resp, int *status, bool *chunked)
{
    return http_body_len(resp, strlen(resp), status, chunked, NULL);
}


/* Decodes a chunked payload in place; returns the new length. */
static size_t dechunk(char *body, size_t len)
{
    size_t in = 0, out = 0;
    while (in < len) {
        char *endp = NULL;
        unsigned long n = strtoul(body + in, &endp, 16);
        if (endp == NULL || endp == body + in) {
            break;
        }
        in = (size_t)(endp - body);
        while (in < len && (body[in] == '\r' || body[in] == '\n')) {
            in++;
        }
        if (n == 0) {
            break;
        }
        if (in + n > len) {
            n = len - in;
        }
        memmove(body + out, body + in, n);
        out += n;
        in += n;
        while (in < len && (body[in] == '\r' || body[in] == '\n')) {
            in++;
        }
    }
    body[out] = 0;
    return out;
}

static char *post_json(const char *path, const char *body, int *status_out, size_t *body_len, char **body_out)
{
    conn_t c = { 0 };
    if (!conn_open(&c)) {
        return NULL;
    }
    char hdr[512];
    const int hl = snprintf(hdr, sizeof(hdr),
                            "POST %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                            "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                            "Content-Length: %u\r\n\r\n",
                            path, s_host, s_key, (unsigned)strlen(body));
    bool ok = conn_write_str(&c, hdr) == 0 && conn_write_all(&c, body, strlen(body));
    char *resp = NULL;
    int status = 0;
    int rlen = 0;
    if (ok) {
        rlen = conn_read_all(&c, &resp, &status);
    }
    conn_close(&c);
    if (resp == NULL) {
        return NULL;
    }
    bool chunked = false;
    size_t blen = 0;
    char *bd = http_body_len(resp, (size_t)rlen, &status, &chunked, &blen);
    if (bd == NULL) {
        return resp;
    }
    if (chunked) {
        blen = dechunk(bd, blen);
    }
    if (status_out != NULL) {
        *status_out = status;
    }
    if (body_len != NULL) {
        *body_len = blen;
    }
    if (body_out != NULL) {
        *body_out = bd;      /* body 指向 resp 内部，调用方只能释放返回值本身 */
    }
    return resp;
}

/* ---------------------------------------------------------------------- ASR */

static bool do_asr(const int16_t *pcm, int samples, char *out, size_t out_cap)
{
    ESP_LOGI(TAG, "ASR: tls connect (pcm %d samples)", samples);
    conn_t c = { 0 };
    if (!conn_open(&c)) {
        ESP_LOGE(TAG, "ASR: tls failed");
        return false;
    }
    const char *boundary = "tgosboundary";
    char head[256];
    snprintf(head, sizeof(head),
             "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"q.wav\"\r\n"
             "Content-Type: audio/wav\r\n\r\n", boundary);
    uint8_t wav[44];
    const uint32_t data_len = (uint32_t)(samples * 2);
    const uint32_t riff_len = 36 + data_len;
    const uint32_t fmt_len = 16, rate = REC_RATE, byte_rate = REC_RATE * 2;
    const uint16_t fmt = 1, ch = 1, bits = 16, block_align = 2;
    memcpy(wav, "RIFF", 4);
    memcpy(wav + 4, &riff_len, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    memcpy(wav + 16, &fmt_len, 4);
    memcpy(wav + 20, &fmt, 2);
    memcpy(wav + 22, &ch, 2);
    memcpy(wav + 24, &rate, 4);
    memcpy(wav + 28, &byte_rate, 4);
    memcpy(wav + 32, &block_align, 2);
    memcpy(wav + 34, &bits, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &data_len, 4);
    char tail[64];
    const int tail_len = snprintf(tail, sizeof(tail), "\r\n--%s--\r\n", boundary);
    const uint32_t total = (uint32_t)strlen(head) + 44 + data_len + (uint32_t)tail_len;
    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "POST /v1/tools/asr HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
             "Authorization: Bearer %s\r\nContent-Type: multipart/form-data; boundary=%s\r\n"
             "Content-Length: %u\r\n\r\n", s_host, s_key, boundary, (unsigned)total);
    bool ok = conn_write_str(&c, hdr) == 0 && conn_write_str(&c, head) == 0 &&
              conn_write_all(&c, wav, 44) &&
              conn_write_all(&c, pcm, (size_t)data_len) &&
              conn_write_all(&c, tail, (size_t)tail_len);
    ESP_LOGI(TAG, "ASR: request sent (%s)", ok ? "ok" : "write failed");
    char *resp = NULL;
    int status = 0;
    int rlen = 0;
    if (ok) {
        rlen = conn_read_all(&c, &resp, &status);
    }
    conn_close(&c);
    ESP_LOGI(TAG, "ASR: response status %d", status);
    if (resp == NULL) {
        return false;
    }
    bool chunked = false;
    char *body = http_body_len(resp, (size_t)rlen, &status, &chunked, NULL);
    if (body != NULL) {
        ESP_LOGW(TAG, "ASR body[%u]: %.300s", (unsigned)strlen(body), body);
    } else {
        ESP_LOGW(TAG, "ASR body NULL");
    }
    size_t blen = strlen(body);
    if (chunked) {
        blen = dechunk(body, blen);
    }
    out[0] = 0;
    if (status != 200) {
        ESP_LOGE(TAG, "asr http %d: %.120s", status, body);
        heap_caps_free(resp);
        return false;
    }
    cJSON *root = cJSON_Parse(body);
    if (root != NULL) {
        const cJSON *t = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(t) && t->valuestring) {
            snprintf(out, out_cap, "%s", t->valuestring);
        }
        cJSON_Delete(root);
    }
    heap_caps_free(resp);
    return out[0] != 0;
}

/* ---------------------------------------------------------------------- TTS */

static bool do_tts(const char *text, int16_t **pcm_out, int *samples_out, int *rate_out)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "text", text);
    cJSON_AddStringToObject(root, "voice_id", s_voice);
    cJSON_AddStringToObject(root, "format", "wav");   /* 眼镜也是要 wav：服务器会回带头的 WAV，方便直接播放 */
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == NULL) {
        return false;
    }
    int status = 0;
    size_t blen = 0;
    ESP_LOGI(TAG, "tts req: %u chars, json %u bytes", (unsigned)strlen(text), (unsigned)strlen(body));
    char *payload = NULL;
    char *resp = post_json("/v1/tools/tts", body, &status, &blen, &payload);
    cJSON_free(body);
    if (resp == NULL || payload == NULL) {
        if (resp != NULL) {
            heap_caps_free(resp);
        }
        return false;
    }
    ESP_LOGW(TAG, "tts hdr[%u]: %.200s", (unsigned)blen, resp);
    if (status != 200 || blen < 44) {
        ESP_LOGE(TAG, "tts http %d: %.120s", status, payload);
        heap_caps_free(resp);
        return false;
    }
    /* 服务器有两种返回：audio/pcm（裸 PCM，rate 写在 Content-Type 里）或 WAV。
     * 之前只按 WAV 解析，遇到裸 PCM 就报 "no data chunk"，所以完全没有声音。 */
    uint8_t *wav = (uint8_t *)payload;
    int rate = 24000;
    const uint8_t *pcm = NULL;
    int pcm_bytes = 0;
    if (blen >= 12 && memcmp(wav, "RIFF", 4) == 0) {
        for (size_t i = 0; i + 8 < blen; i++) {
            if (memcmp(wav + i, "fmt ", 4) == 0 && i + 16 < blen) {
                const uint32_t r = (uint32_t)wav[i + 8] | ((uint32_t)wav[i + 9] << 8) |
                                   ((uint32_t)wav[i + 10] << 16) | ((uint32_t)wav[i + 11] << 24);
                if (r >= 8000 && r <= 48000) {
                    rate = (int)r;
                }
            }
            if (memcmp(wav + i, "data", 4) == 0 && i + 8 <= blen) {
                pcm_bytes = (int)((uint32_t)wav[i + 4] | ((uint32_t)wav[i + 5] << 8) |
                                  ((uint32_t)wav[i + 6] << 16) | ((uint32_t)wav[i + 7] << 24));
                const size_t avail = blen - (i + 8);
                if ((size_t)pcm_bytes > avail) {
                    pcm_bytes = (int)avail;
                }
                pcm = wav + i + 8;
                break;
            }
        }
    } else {
        /* 裸 PCM：rate 从响应头里取（"rate=24000"） */
        const char *rt = strstr(resp, "rate=");
        if (rt != NULL) {
            rate = atoi(rt + 5);
        }
        pcm = wav;
        pcm_bytes = (int)blen;
        ESP_LOGI(TAG, "tts: raw pcm %d bytes @ %d Hz", pcm_bytes, rate);
    }
    if (pcm == NULL || pcm_bytes < 320) {
        ESP_LOGE(TAG, "tts: no audio data (%u bytes)", (unsigned)blen);
        heap_caps_free(resp);
        return false;
    }
    int16_t *out = (int16_t *)heap_caps_malloc((size_t)pcm_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (out == NULL) {
        heap_caps_free(resp);
        return false;
    }
    memcpy(out, pcm, (size_t)pcm_bytes);
    heap_caps_free(resp);
    *pcm_out = out;
    *samples_out = pcm_bytes / 2;
    *rate_out = rate;
    return true;
}

/* ------------------------------------------------------------------- 工具 */

static const char *TOOLS_JSON =
    "[{\"type\":\"function\",\"function\":{\"name\":\"lamp_control\",\"desc"
    "ription\":\"控制台灯：开关、亮度、灯头角度、灯条颜色。角度：0 是抬到最高（朝上），180 是降到最低（朝下）。连续动作（比如跳舞）就连续多次调用，每次改一个角度。"
    "\",\"parameters\":{\"type\":\"object\",\"properties\":{\"power\":{\"ty"
    "pe\":\"boolean\",\"description\":\"true 开灯，false 关灯\"},\"brightness\":"
    "{\"type\":\"integer\",\"minimum\":0,\"maximum\":100,\"description\":\"亮度百分比"
    "\"},\"angle\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":180,\"de"
    "scription\":\"灯头角度：0=最高，180=最低\"},\"color\":{\"type\":\"string\",\"enu"
    "m\":[\"warm\",\"cool\",\"white\",\"red\",\"green\",\"blue\"],\"descrip"
    "tion\":\"灯条颜色\"}},\"required\":[]}}},{\"type\":\"function\",\"function"
    "\":{\"name\":\"lamp_state\",\"description\":\"查询台灯当前状态：开关、亮度、灯头角度、颜色\""
    ",\"parameters\":{\"type\":\"object\",\"properties\":{},\"required\":[]"
    "}}},{\"type\":\"function\",\"function\":{\"name\":\"pc_delegate\",\"de"
    "scription\":\"把任务交给电脑（TG Home 智能体）执行，例如打开程序、查资料、发文件\",\"parameters\":{"
    "\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"string\",\"de"
    "scription\":\"交给电脑执行的自然语言任务\"}},\"required\":[\"task\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"music_play\",\"description\":\"在线搜索并播放一首歌（在网易云/酷我/酷狗等平台聚合搜索，优先选原唱/可播放版本，后台播放；用户想听歌/播放某首歌时调用）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"要搜索的歌名，可带歌手，如 晴天 周杰伦\"}},\"required\":[\"query\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"music_control\",\"description\":\"控制正在播放的音乐：pause 暂停、resume 继续、toggle 暂停/继续切换、stop 停止、status 查询状态（含播放模式）、next 下一首、prev 上一首\",\"parameters\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"pause\",\"resume\",\"toggle\",\"stop\",\"status\",\"next\",\"prev\"],\"description\":\"要执行的操作\"}},\"required\":[\"action\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"music_mode\",\"description\":\"设置播放模式：single 单曲循环（默认，当前歌播完重播）、list 列表循环（本次搜索的可播放曲目循环）、order 顺序播放（播完本次搜索结果后停止）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"mode\":{\"type\":\"string\",\"enum\":[\"single\",\"list\",\"order\"],\"description\":\"播放模式\"}},\"required\":[\"mode\"]}}}]";

static char *exec_lamp_control(const char *args)
{
    int power = -1, brightness = -1, angle = -1;
    const char *color = NULL;
    cJSON *root = cJSON_Parse(args ? args : "{}");
    if (root != NULL) {
        const cJSON *j = cJSON_GetObjectItem(root, "power");
        if (cJSON_IsBool(j)) {
            power = cJSON_IsTrue(j) ? 1 : 0;
        }
        j = cJSON_GetObjectItem(root, "brightness");
        if (cJSON_IsNumber(j)) {
            brightness = (int)j->valuedouble;
        }
        j = cJSON_GetObjectItem(root, "angle");
        if (cJSON_IsNumber(j)) {
            angle = (int)j->valuedouble;
        }
        j = cJSON_GetObjectItem(root, "color");
        if (cJSON_IsString(j)) {
            color = j->valuestring;
        }
    }
    tg_lamp_apply(power, brightness, angle, color);
    const int b = tg_lamp_get_brightness();
    const int a = tg_lamp_get_angle();
    const int p = tg_lamp_get_power();
    char *out = (char *)malloc(96);
    snprintf(out, 96, "{\"ok\":true,\"power\":%d,\"brightness\":%d,\"angle\":%d}", p, b, a);
    if (root != NULL) {
        cJSON_Delete(root);
    }
    return out;
}

static char *exec_lamp_state(const char *args)
{
    (void)args;
    int power = 0, brightness = 0, angle = 0;
    const char *color = "warm";
    tg_lamp_get_state(&power, &brightness, &angle, &color);
    char buf[160];
    snprintf(buf, sizeof(buf),
             "{\"power\":%d,\"brightness\":%d,\"angle\":%d,\"color\":\"%s\"}",
             power, brightness, angle, color ? color : "warm");
    return strdup(buf);
}

static char *exec_music_play(const char *args)
{
    cJSON *root = cJSON_Parse(args ? args : "{}");
    const cJSON *q = root ? cJSON_GetObjectItem(root, "query") : NULL;
    char *out = NULL;
    if (!cJSON_IsString(q) || q->valuestring == NULL || q->valuestring[0] == 0) {
        out = strdup("{\"ok\":false,\"error\":\"missing query\"}");
    } else {
        const bool ok = tg_l2_music_play(q->valuestring);
        char title[96] = "";
        char artist[48] = "";
        char source[16] = "";
        char mode[16] = "";
        int st = TG_MUSIC_STOPPED;
        tg_l2_music_status(title, sizeof(title), artist, sizeof(artist), &st);
        tg_l2_music_source(source, sizeof(source));
        tg_l2_music_mode_name(tg_l2_music_mode_get(), mode, sizeof(mode));
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", ok);
        cJSON_AddNumberToObject(res, "state", st);
        cJSON_AddStringToObject(res, "title", title);
        cJSON_AddStringToObject(res, "artist", artist);
        cJSON_AddStringToObject(res, "source", source);
        cJSON_AddStringToObject(res, "mode", mode);
        if (!ok) {
            cJSON_AddStringToObject(res, "error", "no playable result (VIP/copyright songs may be unavailable)");
        }
        out = cJSON_PrintUnformatted(res);
        cJSON_Delete(res);
    }
    if (root != NULL) {
        cJSON_Delete(root);
    }
    return out;
}

static char *exec_music_control(const char *args)
{
    cJSON *root = cJSON_Parse(args ? args : "{}");
    const cJSON *a = root ? cJSON_GetObjectItem(root, "action") : NULL;
    const char *action = (cJSON_IsString(a) && a->valuestring != NULL) ? a->valuestring : "status";
    int st = tg_l2_music_control(action);
    char title[96] = "";
    char artist[48] = "";
    char source[16] = "";
    char mode[16] = "";
    tg_l2_music_status(title, sizeof(title), artist, sizeof(artist), &st);
    tg_l2_music_source(source, sizeof(source));
    tg_l2_music_mode_name(tg_l2_music_mode_get(), mode, sizeof(mode));
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", strcmp(action, "status") == 0 || st == TG_MUSIC_PLAYING ||
                                   st == TG_MUSIC_PAUSED || strcmp(action, "stop") == 0);
    cJSON_AddStringToObject(res, "action", action);
    cJSON_AddNumberToObject(res, "state", st);
    cJSON_AddStringToObject(res, "title", title);
    cJSON_AddStringToObject(res, "artist", artist);
    cJSON_AddStringToObject(res, "source", source);
    cJSON_AddStringToObject(res, "mode", mode);
    char *out = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    if (root != NULL) {
        cJSON_Delete(root);
    }
    return out;
}

static char *exec_music_mode(const char *args)
{
    cJSON *root = cJSON_Parse(args ? args : "{}");
    const cJSON *m = root ? cJSON_GetObjectItem(root, "mode") : NULL;
    const char *req = (cJSON_IsString(m) && m->valuestring != NULL) ? m->valuestring : "";
    int set = tg_l2_music_mode_set(req);
    char mode[16] = "";
    tg_l2_music_mode_name(tg_l2_music_mode_get(), mode, sizeof(mode));
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", set >= 0);
    cJSON_AddStringToObject(res, "mode", mode);
    if (set < 0) {
        cJSON_AddStringToObject(res, "error", "unknown mode (use single/list/order)");
    }
    char *out = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    if (root != NULL) {
        cJSON_Delete(root);
    }
    return out;
}

/* ================= PC 传话链路（照搬智能眼镜 tg_shell 的 pc_link 机制） =================
 * 与眼镜一致：
 *   - TGH 绑定设备时在 /bind 请求里下发 pc_url（http://<电脑>:5001）与 pc_key（bridge_api_key）；
 *     没配到时用 UDP 广播 TGH-DISCOVER 自动发现电脑（TGH 的 api_server/lan_discovery 会应答 api 地址）。
 *   - 工具 pc_delegate 只把任务入队，然后在最多 20 秒内等电脑确认（ack），不再"发出去就当成功"。
 *   - 后台 pc_link 任务负责 POST /api/agent/task、轮询 /api/agent/task/status/<id>，
 *     完成后把电脑的最终回答显示到屏幕上（相当于眼镜的 toast）。
 */
extern const char *tg_lan_pc_url(void);
extern const char *tg_lan_pc_key(void);

static char s_pc_task[512];
static volatile bool s_pc_task_ready;
static volatile int s_pc_ack_seq;
static volatile int s_pc_ack_state;   /* 0 pending, 1 accepted, 2 failed */
static char s_pc_url_found[128];      /* UDP 自动发现到的电脑桥接地址 */
static char s_pc_task_id[48];
static volatile int s_pc_task_wait;

/* 单个 HTTP 请求到电脑桥接服务（复用眼镜 pc_link_http 的做法：直连 TCP、带设备头）。 */
static bool pc_http(const char *method, const char *path, const char *body, char *out, int out_len)
{
    int fd = -1;
    bool ok = false;
    if (out != NULL && out_len > 0) {
        out[0] = 0;
    }
    const char *url = tg_lan_pc_url();
    if (url == NULL || url[0] == 0) {
        url = s_pc_url_found;
    }
    if (url == NULL || strncmp(url, "http://", 7) != 0) {
        return false;
    }
    char hostport[96];
    snprintf(hostport, sizeof(hostport), "%.80s", url + 7);
    int port = 80;
    char *slash = strchr(hostport, '/');
    if (slash != NULL) {
        *slash = 0;
    }
    char *colon = strrchr(hostport, ':');
    if (colon != NULL) {
        port = atoi(colon + 1);
        *colon = 0;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)port);
    dst.sin_addr.s_addr = inet_addr(hostport);
    if (dst.sin_addr.s_addr == INADDR_NONE) {
        ESP_LOGW(TAG, "pc link: bad host '%s'", hostport);
        return false;
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    struct timeval tv = { .tv_sec = 4, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
        static char req[1024];
        const char *key = tg_lan_pc_key();
        int n = snprintf(req, sizeof(req),
                         "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n"
                         "X-Device-Name: 台灯L2\r\nX-Device-Kind: lamp\r\n",
                         method, path, hostport, port);
        if (key != NULL && key[0] != 0) {
            n += snprintf(req + n, sizeof(req) - n, "X-API-Key: %s\r\n", key);
        }
        const int blen = (body != NULL) ? (int)strlen(body) : 0;
        if (blen > 0) {
            n += snprintf(req + n, sizeof(req) - n,
                          "Content-Type: application/json\r\nContent-Length: %d\r\n", blen);
        }
        n += snprintf(req + n, sizeof(req) - n, "\r\n%s", blen > 0 ? body : "");
        if (n > 0 && n < (int)sizeof(req) && send(fd, req, n, 0) == n) {
            if (out != NULL && out_len > 0) {
                int total = 0;
                while (total < out_len - 1) {
                    const int r = recv(fd, out + total, out_len - 1 - total, 0);
                    if (r <= 0) {
                        break;
                    }
                    total += r;
                    out[total] = 0;
                    if (strstr(out, "\r\n\r\n") != NULL &&
                        (strstr(out, "\"task_id\"") != NULL || strstr(out, "\"status\"") != NULL)) {
                        break;
                    }
                }
                ok = total > 0;
            } else {
                ok = true;
            }
        }
    }
    close(fd);
    return ok;
}

/* UDP 广播发现电脑：发 TGH-DISCOVER，解析应答里的 "api":"http://<电脑IP>:5001"。 */
static bool pc_discover(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return false;
    }
    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 600000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(9999);
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    const char *probe = "TGH-DISCOVER";
    bool found = false;
    for (int attempt = 0; attempt < 3 && !found; attempt++) {
        sendto(sock, probe, strlen(probe), 0, (struct sockaddr *)&to, sizeof(to));
        const int64_t until = esp_timer_get_time() + 700000;
        while (esp_timer_get_time() < until && !found) {
            char buf[512];
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            const int n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
            if (n <= 0) {
                break;
            }
            buf[n] = 0;
            if (strstr(buf, "\"tgh\"") == NULL) {
                continue;
            }
            char url[128] = "";
            const char *pa = strstr(buf, "\"api\":\"");
            if (pa != NULL) {
                pa += 7;
                size_t o = 0;
                while (*pa != 0 && *pa != '"' && o + 1 < sizeof(url)) {
                    url[o++] = *pa++;
                }
                url[o] = 0;
            }
            if (url[0] == 0 || strstr(url, "://127.") != NULL) {
                /* 兼容旧版应答（api 写成了请求方地址）：用应答来源 IP + port 兜底 */
                const char *pp = strstr(buf, "\"port\":");
                int port = pp ? atoi(pp + 7) : 5001;
                snprintf(url, sizeof(url), "http://%s:%d", inet_ntoa(from.sin_addr), port > 0 ? port : 5001);
            }
            snprintf(s_pc_url_found, sizeof(s_pc_url_found), "%s", url);
            found = true;
        }
    }
    close(sock);
    if (found) {
        ESP_LOGI(TAG, "pc link: discovered computer at %s", s_pc_url_found);
    }
    return found;
}

static void pc_link_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(12000));   /* 等 Wi-Fi / lwIP 起来（与眼镜一致） */
    static char body[1024];
    static char out[2048];
    for (;;) {
        const char *url = tg_lan_pc_url();
        if (url == NULL || url[0] == 0) {
            url = s_pc_url_found;
        }
        if (url == NULL || url[0] == 0) {
            if (pc_discover()) {
                vTaskDelay(pdMS_TO_TICKS(400));
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        if (s_pc_task_ready) {
            s_pc_task_ready = false;
            /* JSON 转义（保持 UTF-8 整字符，与眼镜相同） */
            static char esc[900];
            size_t eo = 0;
            for (const char *q = s_pc_task; q != NULL && *q != 0; ) {
                const unsigned char c = (unsigned char)*q;
                size_t clen = 1;
                if ((c & 0xE0) == 0xC0) {
                    clen = 2;
                } else if ((c & 0xF0) == 0xE0) {
                    clen = 3;
                } else if ((c & 0xF8) == 0xF0) {
                    clen = 4;
                }
                if (clen > 1) {
                    bool whole = (eo + clen + 8 < sizeof(esc));
                    for (size_t k = 1; whole && k < clen; k++) {
                        if (((unsigned char)q[k] & 0xC0) != 0x80) {
                            whole = false;
                        }
                    }
                    if (!whole) {
                        if (eo + clen + 8 >= sizeof(esc)) {
                            break;
                        }
                        q++;
                        continue;
                    }
                    memcpy(esc + eo, q, clen);
                    eo += clen;
                    q += clen;
                    continue;
                }
                if (c == '"' || c == (char)92) {
                    if (eo + 10 >= sizeof(esc)) {
                        break;
                    }
                    esc[eo++] = (char)92;
                    esc[eo++] = (char)c;
                } else if (c >= 0x20) {
                    if (eo + 10 >= sizeof(esc)) {
                        break;
                    }
                    esc[eo++] = (char)c;
                }
                q++;
            }
            esc[eo] = 0;
            snprintf(body, sizeof(body),
                     "{\"task\":\"%s\",\"auto_confirm\":false,\"max_iterations\":10}", esc);
            if (pc_http("POST", "/api/agent/task", body, out, sizeof(out)) &&
                strstr(out, "\"task_id\"") != NULL) {
                s_pc_ack_state = 1;
                const char *tid = strstr(out, "\"task_id\":\"");
                s_pc_task_id[0] = 0;
                if (tid != NULL) {
                    tid += 11;
                    size_t k = 0;
                    while (*tid != 0 && *tid != '"' && k + 1 < sizeof(s_pc_task_id)) {
                        s_pc_task_id[k++] = *tid++;
                    }
                    s_pc_task_id[k] = 0;
                }
                s_pc_task_wait = s_pc_task_id[0] != 0 ? 1 : 0;
                ESP_LOGI(TAG, "pc link: task accepted id=%s", s_pc_task_id);
            } else {
                s_pc_ack_state = 2;
                ESP_LOGW(TAG, "pc link: task rejected / unreachable, reply=%.160s", out);
            }
            s_pc_ack_seq++;
            vTaskDelay(pdMS_TO_TICKS(900));
            continue;
        }
        if (s_pc_task_wait && s_pc_task_id[0] != 0) {
            char path[96];
            snprintf(path, sizeof(path), "/api/agent/task/status/%s", s_pc_task_id);
            if (pc_http("GET", path, NULL, out, sizeof(out)) &&
                strstr(out, "\"status\":\"done\"") != NULL) {
                const char *fin = strstr(out, "\"final\":\"");
                static char say[360];
                size_t o = 0;
                if (fin != NULL) {
                    fin += 9;
                    while (*fin != 0 && *fin != '"' && o + 2 < sizeof(say)) {
                        if (*fin == (char)92 && (fin[1] == 'n' || fin[1] == 'r')) {
                            say[o++] = ' ';
                            fin += 2;
                            continue;
                        }
                        if (*fin == (char)92 && fin[1] != 0) {
                            fin++;
                        }
                        say[o++] = *fin++;
                    }
                }
                say[o] = 0;
                ESP_LOGI(TAG, "pc link: task done, answer=%s", say);
                if (o > 0) {
                    char line[420];
                    snprintf(line, sizeof(line), "电脑回复：%s", say);
                    tg_l2_ui_ai_line("ai", line);
                    tg_l2_ui_ai_touch();
                }
                s_pc_task_wait = 0;
                s_pc_task_id[0] = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(1200));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(600));
    }
}

static char *exec_pc_delegate(const char *args)
{
    cJSON *root = cJSON_Parse(args ? args : "{}");
    const cJSON *t = root ? cJSON_GetObjectItem(root, "task") : NULL;
    if (!cJSON_IsString(t) || t->valuestring == NULL) {
        if (root) cJSON_Delete(root);
        return strdup("{\"ok\":false,\"error\":\"missing task\"}");
    }
    /* 入队给 pc_link 任务（保持 UTF-8 整字符不截断） */
    const unsigned char *src = (const unsigned char *)t->valuestring;
    size_t w = 0;
    while (*src != 0 && w + 5 < sizeof(s_pc_task)) {
        const unsigned char c = *src;
        size_t clen = 1;
        if ((c & 0xE0) == 0xC0) {
            clen = 2;
        } else if ((c & 0xF0) == 0xE0) {
            clen = 3;
        } else if ((c & 0xF8) == 0xF0) {
            clen = 4;
        }
        if (w + clen + 1 >= sizeof(s_pc_task)) {
            break;
        }
        bool whole = true;
        for (size_t k = 1; k < clen; k++) {
            if (((unsigned char)src[k] & 0xC0) != 0x80) {
                whole = false;
            }
        }
        if (!whole) {
            src++;
            continue;
        }
        memcpy(s_pc_task + w, src, clen);
        w += clen;
        src += clen;
    }
    s_pc_task[w] = 0;
    if (root) cJSON_Delete(root);
    if (w == 0) {
        return strdup("{\"ok\":false,\"error\":\"empty task\"}");
    }
    const int before = s_pc_ack_seq;
    s_pc_ack_state = 0;
    s_pc_task_ready = true;
    /* 等电脑确认收下（最多 20 秒）：之前"发出去就报成功"会导致根本没送达也显示成功 */
    int acked = -1;
    for (int i = 0; i < 80; i++) {
        vTaskDelay(pdMS_TO_TICKS(250));
        if (s_pc_ack_seq != before) {
            acked = s_pc_ack_state;
            break;
        }
    }
    ESP_LOGI(TAG, "pc_delegate: acked=%d task=%.120s", acked, s_pc_task);
    if (acked == 1) {
        return strdup("{\"ok\":true,\"forwarded\":true}");
    }
    if (acked == 2) {
        return strdup("{\"ok\":false,\"error\":\"computer rejected the task\"}");
    }
    return strdup("{\"ok\":false,\"error\":\"computer unreachable (no bridge reply)\"}");
}

static void speak_sentences(const char *text);
static char *chat_with_tools(const char *user_text)
{
    /* 历史跨轮保留：再次进入助手页可以接着上一段对话继续聊。 */
    cJSON *messages = s_hist;
    if (messages == NULL) {
        messages = cJSON_CreateArray();
        s_hist = messages;
    }
    bool hist_empty = (cJSON_GetArraySize(messages) == 0);
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content",
                            "你是TGAI，是一个全能AI助手，不是任何其他公司的产品（如Claude、ChatGPT等）。\n"
                            "对于用户的需求请你思考。\n\n"
                            "通用问题：\n1.思考用户请求\n2.思考多种结果\n3.分析用户情绪\n4.给出符合用户情绪的结果\n\n"
                            "代码问题：\n1.分析用户请求\n2.分析代码\n3.举一反三解析用户请求中暗藏的含义\n"
                            "4.再次询问用户，得到全部信息则下一步，否则回到 1\n"
                            "5.思考最激进方案与最保守方案\n"
                            "6.统一采用最保守最稳定方案编写代码（特殊要求遵守用户请求）\n\n"
                            "输出要求：回答要短、口语化，像面对面说话，一次只讲一两句关键内容；要用换行把不同的意思分到不同行，让屏幕上更好读；禁止使用 Markdown（不要用 **、#、- 列表、表格、代码块等标记）；不要主动介绍自己的运行环境、设备功能或能力清单，用户问起再简单回答。\n"
                            "台灯工具：需要改变台灯状态（开关 / 亮度 / 角度 / 颜色）时必须先调用 lamp_control，不能只用文字答应；角度 0 度是抬到最高，180 度是降到最低，不确定当前角度时先调用 lamp_state 查询；要做连续动作（比如跳舞）就连续多次调用 lamp_control 改变角度；需要电脑做事时调用 pc_delegate。\n"
                            "音乐工具：用户想听歌 / 播放某首歌（如“放一首晴天”“播放周杰伦的稻香”）时必须调用 music_play(query=歌名)，不能只用文字答应；暂停 / 继续 / 停止 / 切换音乐调用 music_control(action=pause/resume/stop/toggle)；下一首 / 上一首只调用 music_control(action=next/prev)，不要因此擅自改播放模式；播放模式默认单曲循环，只有用户明确说“单曲循环 / 列表循环 / 顺序播放”时才调用 music_mode(mode=single/list/order)；列表循环是在本次搜索的可播放曲目里循环，顺序播放播完本次结果后停止；音乐由台灯在网易云、酷我、酷狗等多个平台聚合搜索并后台播放，优先选原唱/可播放版本，说话时自动压低音量，录音时自动暂停。");
    if (hist_empty) {
        cJSON_AddItemToArray(messages, sys);
    } else {
        cJSON_Delete(sys);
    }
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", user_text);
    cJSON_AddItemToArray(messages, u);

    char *final_text = NULL;
    for (int round = 0; round < CHAT_ROUNDS_MAX; round++) {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddStringToObject(req, "model", s_model);
        cJSON_AddItemToObject(req, "messages", cJSON_Duplicate(messages, 1));
        cJSON *tools = cJSON_Parse(TOOLS_JSON);
        if (tools) {
            cJSON_AddItemToObject(req, "tools", tools);
            cJSON_AddStringToObject(req, "tool_choice", "auto");
        }
        char *body = cJSON_PrintUnformatted(req);
        cJSON_Delete(req);
        if (body == NULL) {
            break;
        }
        int status = 0;
        size_t blen = 0;
        ESP_LOGI(TAG, "chat: round %d request", round);
        char *payload = NULL;
        char *resp = post_json("/v1/chat/completions", body, &status, &blen, &payload);
        ESP_LOGI(TAG, "chat: round %d status %d len %u", round, status, (unsigned)blen);
        cJSON_free(body);
        if (resp == NULL) {
            break;
        }
        if (status != 200) {
            ESP_LOGE(TAG, "chat http %d: %.160s", status, payload ? payload : "");
            heap_caps_free(resp);
            break;
        }
        cJSON *root = cJSON_Parse(payload);
        heap_caps_free(resp);
        if (root == NULL) {
            ESP_LOGE(TAG, "chat json parse failed");
            break;
        }
        const cJSON *choices = cJSON_GetObjectItem(root, "choices");
        const cJSON *msg = choices ? cJSON_GetArrayItem(choices, 0) : NULL;
        msg = msg ? cJSON_GetObjectItem(msg, "message") : NULL;
        if (msg == NULL) {
            cJSON_Delete(root);
            break;
        }
        const cJSON *content = cJSON_GetObjectItem(msg, "content");
        const cJSON *tool_calls = cJSON_GetObjectItem(msg, "tool_calls");
        if (content && cJSON_IsString(content) && content->valuestring && content->valuestring[0]) {
            free(final_text);
            final_text = strdup(content->valuestring);
        }
        if (!tool_calls || !cJSON_IsArray(tool_calls) || cJSON_GetArraySize(tool_calls) == 0) {
            /* 最终回答必须写回历史，否则下一轮历史停在 user/tool 消息上，模型会继续回答上一轮。 */
            if (content && cJSON_IsString(content) && content->valuestring) {
                cJSON *am = cJSON_CreateObject();
                cJSON_AddStringToObject(am, "role", "assistant");
                cJSON_AddStringToObject(am, "content", content->valuestring);
                cJSON_AddItemToArray(messages, am);
            } else if (final_text != NULL) {
                cJSON *am = cJSON_CreateObject();
                cJSON_AddStringToObject(am, "role", "assistant");
                cJSON_AddStringToObject(am, "content", final_text);
                cJSON_AddItemToArray(messages, am);
            }
            cJSON_Delete(root);
            break;
        }
        /* assistant message with tool_calls must be appended verbatim for the next round */
        cJSON *asst = cJSON_CreateObject();
        cJSON_AddStringToObject(asst, "role", "assistant");
        cJSON_AddItemToObject(asst, "tool_calls", cJSON_Duplicate(tool_calls, 1));
        if (content && cJSON_IsString(content)) {
            cJSON_AddStringToObject(asst, "content", content->valuestring);
        } else {
            cJSON_AddNullToObject(asst, "content");
        }
        cJSON_AddItemToArray(messages, asst);

        const int n = cJSON_GetArraySize(tool_calls);
        for (int i = 0; i < n; i++) {
            const cJSON *tc = cJSON_GetArrayItem(tool_calls, i);
            const cJSON *id = cJSON_GetObjectItem(tc, "id");
            const cJSON *fn = cJSON_GetObjectItem(tc, "function");
            const cJSON *name = fn ? cJSON_GetObjectItem(fn, "name") : NULL;
            const cJSON *args = fn ? cJSON_GetObjectItem(fn, "arguments") : NULL;
            const char *nstr = (name && cJSON_IsString(name)) ? name->valuestring : "";
            const char *astr = (args && cJSON_IsString(args)) ? args->valuestring : "{}";
            ESP_LOGI(TAG, "tool call: %s(%s)", nstr, astr);
            char *result = NULL;
            if (strcmp(nstr, "lamp_control") == 0) {
                result = exec_lamp_control(astr);

            } else if (strcmp(nstr, "lamp_state") == 0) {
                result = exec_lamp_state(astr);
            } else if (strcmp(nstr, "pc_delegate") == 0) {
                result = exec_pc_delegate(astr);
            } else if (strcmp(nstr, "music_play") == 0) {
                result = exec_music_play(astr);
            } else if (strcmp(nstr, "music_control") == 0) {
                result = exec_music_control(astr);
            } else if (strcmp(nstr, "music_mode") == 0) {
                result = exec_music_mode(astr);
            } else {
                result = strdup("{\"ok\":false,\"error\":\"unknown tool\"}");
            }
            /* 工具执行结果也显示在屏幕上，用户能看到"确实调用了"。 */
            if (result != NULL) {
                char line[72];
                snprintf(line, sizeof(line), "%s %s",
                         strstr(result, "\"ok\":true") != NULL ? "成功" : "失败", nstr);
                ESP_LOGI(TAG, "ui tool line: [工具%s]", line);
                tg_l2_ui_ai_line("t", line);
            }
            cJSON *tm = cJSON_CreateObject();
            cJSON_AddStringToObject(tm, "role", "tool");
            cJSON_AddStringToObject(tm, "tool_call_id",
                                    (id && cJSON_IsString(id)) ? id->valuestring : "");
            cJSON_AddStringToObject(tm, "content", result ? result : "{}");
            cJSON_AddItemToArray(messages, tm);
            free(result);
        }
        cJSON_Delete(root);
    }
    /* 只保留最近 24 条（system + 12 轮），防止无限增长 */
    while (cJSON_GetArraySize(s_hist) > 24) {
        cJSON_DeleteItemFromArray(s_hist, 1);
    }
    return final_text;
}

/* ------------------------------------------------------------- 录音与播放 */

/* 线性重采样到 32 kHz（I2S 发送端固定 32k；音乐由 tg_l2_music 直接输出 32k）。 */
static void play_resampled(const int16_t *pcm, int samples, int rate)
{
    if (samples <= 0) {
        return;
    }
    if (rate == PLAY_RATE) {
        tg_audio_play_pcm(pcm, samples);
        return;
    }
    const int out_n = (int)((int64_t)samples * PLAY_RATE / rate);
    int16_t *buf = (int16_t *)heap_caps_malloc(1280 * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return;
    }
    for (int i = 0; i < out_n; i += 640) {
        int n = out_n - i;
        if (n > 640) {
            n = 640;
        }
        for (int k = 0; k < n; k++) {
            const int64_t src = (int64_t)(i + k) * rate / PLAY_RATE;
            if (src >= samples) {
                buf[k] = 0;
            } else {
                buf[k] = pcm[src];
            }
        }
        tg_audio_play_pcm(buf, n);
    }
    heap_caps_free(buf);
}

/* 按 VAD 录音：等开口（最多 4 秒），然后录到静音 700 ms 或 6 秒上限。 */
static int record_vad(int16_t *dst, int max_samples)
{
    const int chunk = 320;               /* 20 ms */
    const int gate = 500;                /* RMS 门限 */
    int total = 0, silent_ms = 0, waited_ms = 0;
    bool speaking = false;
    int16_t buf[320];
    while (total + chunk <= max_samples && waited_ms < 6000) {
        const int got = tg_audio_record(buf, chunk);
        if (got <= 0) {
            break;
        }
        long long sq = 0;
        for (int i = 0; i < got; i++) {
            sq += (long long)buf[i] * buf[i];
        }
        const int rms = (int)sqrt((double)sq / got);
        static int dbg;
        if (dbg < 12) {
            int peak = 0;
            for (int k = 0; k < got; k++) {
                const int v = buf[k] < 0 ? -buf[k] : buf[k];
                if (v > peak) peak = v;
            }
            ESP_LOGI(TAG, "rms dbg: %d peak=%d", rms, peak);
            dbg++;
        }
        if (rms > gate) {
            speaking = true;
            silent_ms = 0;
        } else if (speaking) {
            silent_ms += 20;
        } else {
            waited_ms += 20;
        }
        if (speaking) {
            memcpy(dst + total, buf, (size_t)got * sizeof(int16_t));
            total += got;
            if (silent_ms >= 700) {
                break;
            }
        }
    }
    return total;
}

/* ------------------------------------------------------------- 一次对话 */


/* TLS 证书校验需要正确系统时间。SNTP 在不放行 UDP 123 的热点上会失败（实测同步不了），
 * 所以先等 SNTP，再兜底从电脑 TGH 的 HTTP Date 响应头取时间。 */

/* esp-idf 打开了 MBEDTLS_PLATFORM_TIME_ALT，却没有注册时间回调，mbedtls 拿到的时间是 0（1970），
 * 所以证书一律被判成"已过期"(-0x2700 flags=0x1)。这里把它接到系统时间上。 */

static int tgh_http_get_date(char *out, size_t cap)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return -1;
    }
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)s_pc_port);
    dst.sin_addr.s_addr = inet_addr(s_pc_host);
    if (connect(sock, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
        close(sock);
        return -1;
    }
    char req[256];
    const int rl = snprintf(req, sizeof(req),
                            "HEAD / HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
                            s_pc_host, s_pc_port);
    if (send(sock, req, (size_t)rl, 0) != rl) {
        close(sock);
        return -1;
    }
    char buf[1024];
    int n = (int)recv(sock, buf, sizeof(buf) - 1, 0);
    close(sock);
    if (n <= 0) {
        return -1;
    }
    buf[n] = 0;
    const char *d = strstr(buf, "Date: ");
    if (d == NULL) {
        return -1;
    }
    d += 6;
    size_t i = 0;
    while (d[i] && d[i] != '\r' && d[i] != '\n' && i < cap - 1) {
        out[i] = d[i];
        i++;
    }
    out[i] = 0;
    return (int)i;
}

/* newlib 没声明 timegm，这里直接用公历算法算 UTC 秒数。 */
static long long days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long long)era * 146097LL + (long long)doe - 719468LL;
}

static bool ensure_time(void)
{
    ESP_LOGI(TAG, "ensure_time entry: now=%ld", (long)time(NULL));
    if (time(NULL) > 1700000000) {
        return true;
    }
    ESP_LOGW(TAG, "time not set, trying SNTP briefly");
    for (int i = 0; i < 10; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (time(NULL) > 1700000000) {
            ESP_LOGI(TAG, "SNTP synced, time=%ld", (long)time(NULL));
            return true;
        }
    }
    char date[64] = "";
    const int dlen = tgh_http_get_date(date, sizeof(date));
    ESP_LOGW(TAG, "sntp failed, TGH date header len=%d [%s]", dlen, dlen > 0 ? date : "");
    if (dlen > 0) {
        /* 形如 "Sun, 14 Dec 2026 05:20:00 GMT"：newlib 没有 strptime，手动解析。 */
        char mon[8] = {0};
        int dd = 0, yy = 0, hh = 0, mm = 0, ss = 0;
        if (sscanf(date, "%*3s, %d %3s %d %d:%d:%d", &dd, mon, &yy, &hh, &mm, &ss) == 6) {
            static const char *k_mon[12] = {"Jan","Feb","Mar","Apr","May","Jun",
                                            "Jul","Aug","Sep","Oct","Nov","Dec"};
            int m = 0;
            for (int i = 0; i < 12; i++) {
                if (strncasecmp(mon, k_mon[i], 3) == 0) {
                    m = i + 1;
                    break;
                }
            }
            if (m > 0) {
                const long long days = days_from_civil(yy, (unsigned)m, (unsigned)dd);
                const time_t t = (time_t)(days * 86400LL + hh * 3600 + mm * 60 + ss);
                struct timeval now = { .tv_sec = t, .tv_usec = 0 };
                settimeofday(&now, NULL);
                ESP_LOGI(TAG, "time from TGH Date header: %s -> %ld", date, (long)t);
                return time(NULL) > 1700000000;
            }
        }
    }
    ESP_LOGE(TAG, "cannot determine time: TLS will fail");
    return false;
}


/* 录音电平随距离变化很大（实测 10cm 说话可到 -20dB，1 米外只有 -35dB），
 * 送 ASR 前统一归一到峰值约 -3dB，避免"太小声识别不出"。 */
static void normalize_pcm(int16_t *pcm, int samples)
{
    int peak = 0;
    for (int i = 0; i < samples; i++) {
        const int v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (v > peak) {
            peak = v;
        }
    }
    if (peak < 200) {
        ESP_LOGW(TAG, "agc: too quiet (peak %d), skip", peak);
        return;
    }
    float gain = (32767.0f * 0.85f) / (float)peak;
    if (gain > 24.0f) {
        gain = 24.0f;
    }
    if (gain < 1.0f) {
        gain = 1.0f;
    }
    for (int i = 0; i < samples; i++) {
        int v = (int)(pcm[i] * gain);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        pcm[i] = (int16_t)v;
    }
    ESP_LOGI(TAG, "agc: peak %d -> gain %.1fx", peak, (double)gain);
}

void tg_l2_ai_converse(void)
{
    ESP_LOGI(TAG, "AI: converse entry");
    ESP_LOGI(TAG, "step1 ui page");
    tg_l2_ui_ai_page(1);
    ESP_LOGI(TAG, "step2 config");
    if (!load_config()) {
        ESP_LOGE(TAG, "step2 config failed");
        ESP_LOGW(TAG, "no key: cannot run the assistant");
        tg_l2_ui_ai_line("ai", "还没配置 API key");
        tg_l2_ui_ai_page(0);
        return;
    }
    ensure_time();
    const int64_t t0 = esp_timer_get_time();
    tg_l2_ui_ai_state(1, 0);            /* 聆听 */

    int16_t *rec = (int16_t *)heap_caps_malloc(REC_MAX_SAMPLES * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rec == NULL) {
        tg_l2_ui_ai_state(0, 0);
        return;
    }
    ESP_LOGI(TAG, "step3 record start");
    tg_l2_music_asr_begin();
    const int samples = record_vad(rec, REC_MAX_SAMPLES);
    tg_l2_music_asr_end();
    ESP_LOGI(TAG, "step4 record done");
    ESP_LOGI(TAG, "recorded %d samples (%d ms)", samples, samples * 1000 / REC_RATE);
    if (samples < REC_RATE / 4) {
        ESP_LOGW(TAG, "too short, ignoring");
        heap_caps_free(rec);
        tg_l2_ui_ai_line("ai", "没听清，再说一次");
        tg_l2_ui_ai_state(0, 0);
        tg_l2_ui_ai_page(0);
        return;
    }

    tg_l2_ui_ai_state(2, 0);            /* 思考 */
    char text[512] = "";
    if (s_last_pcm != NULL) {
        heap_caps_free(s_last_pcm);
    }
    s_last_pcm = rec;
    s_last_samples = samples;
    normalize_pcm(rec, samples);
    if (!do_asr(rec, samples, text, sizeof(text))) {
        ESP_LOGE(TAG, "asr failed");
        tg_l2_ui_ai_line("ai", "识别失败，检查网络后再试");
        tg_l2_ui_ai_state(0, 0);
        tg_l2_ui_ai_page(0);
        return;
    }
    ESP_LOGI(TAG, "ASR: %s", text);
    tg_l2_ui_ai_line("user", text);

    char *answer = chat_with_tools(text);
    if (answer == NULL || answer[0] == 0) {
        ESP_LOGW(TAG, "empty answer");
        free(answer);
        tg_l2_ui_ai_line("ai", "（没有回答）");
        tg_l2_ui_ai_state(0, 0);
        tg_l2_ui_ai_page(0);
        return;
    }
    ESP_LOGI(TAG, "AI: %s", answer);
    tg_l2_ui_ai_line("ai", answer);

    tg_l2_ui_ai_state(3, 0);            /* 说话 */
    int16_t *tts = NULL;
    int tts_samples = 0, tts_rate = 16000;
    if (do_tts(answer, &tts, &tts_samples, &tts_rate)) {
        play_resampled(tts, tts_samples, tts_rate);
        heap_caps_free(tts);
    }
    free(answer);
    tg_l2_ui_ai_state(0, 0);
    tg_l2_ui_ai_page(0);
    ESP_LOGI(TAG, "turn done in %d ms", (int)((esp_timer_get_time() - t0) / 1000));
}

static void rec_task(void *arg)
{
    (void)arg;
    const int want = REC_RATE * (s_rec_sec > 0 ? s_rec_sec : 5);
    int16_t *buf = (int16_t *)heap_caps_malloc((size_t)want * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        vTaskDelete(NULL);
        return;
    }
    int got = 0;
    while (got < want) {
        int chunk = want - got;
        if (chunk > 160) chunk = 160;
        const int n = tg_audio_record(buf + got, chunk);
        if (n <= 0) break;
        got += n;
    }
    if (s_last_pcm != NULL) {
        heap_caps_free(s_last_pcm);
    }
    s_last_pcm = buf;
    s_last_samples = got;
    ESP_LOGI(TAG, "rec: captured %d samples (%.1f s)", got, (double)got / REC_RATE);
    vTaskDelete(NULL);
}

void tg_l2_ai_set_rec_seconds(int sec)
{
    s_rec_sec = sec < 1 ? 1 : (sec > 20 ? 20 : sec);
}

void tg_l2_ai_record_async(void)
{
    xTaskCreate(rec_task, "ai_rec", 8192, NULL, 5, NULL);
}

/* 调试/联调用：跳过录音和 ASR，直接用给定文本跑一遍对话（含工具调用和 TTS）。
 * HTTP /cmd?cmd=aiask 文本  会走这里，方便在没有麦克风配合时验证链路。 */
static void ask_task(void *arg)
{
    char *text = (char *)arg;
    const int64_t t0 = esp_timer_get_time();
    tg_l2_ui_ai_page(1);
    if (!load_config()) {
        tg_l2_ui_ai_line("ai", "no api key");
        tg_l2_ui_ai_page(0);
        free(text);
        vTaskDelete(NULL);
        return;
    }
    ensure_time();
    ESP_LOGI(TAG, "ask: %s", text);
    tg_l2_ui_ai_line("user", text);
    tg_l2_ui_ai_state(2, 0);
    char *answer = chat_with_tools(text);
    if (answer == NULL || answer[0] == 0) {
        tg_l2_ui_ai_line("ai", "(no answer)");
        tg_l2_ui_ai_state(0, 0);
        tg_l2_ui_ai_page(0);
        free(text);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "AI: %s", answer);
    tg_l2_ui_ai_state(3, 0);
    speak_sentences(answer);
    free(answer);
    free(text);
    tg_l2_ui_ai_state(0, 0);
    tg_l2_ui_ai_page(0);
    ESP_LOGI(TAG, "ask done in %d ms", (int)((esp_timer_get_time() - t0) / 1000));
    vTaskDelete(NULL);
}


/* 照搬眼镜的策略：长回答不整段合成，按句子切开逐句 TTS 播放。
 * 整段 200+ 字会生成 5MB 左右的 PCM，PSRAM 和播放缓冲都吃不消（表现就是完全没声音）。 */
/* 去掉 Markdown 标记：TTS 念 ** 和 # 会很怪。 */
static void strip_md(char *t)
{
    char *w = t;
    for (char *r = t; *r != 0; r++) {
        if (*r == '*' || *r == '#' || *r == '`' || *r == '~' || *r == '_') {
            continue;
        }
        *w++ = *r;
    }
    *w = 0;
}


/* ---------------- 流水线朗读 ----------------
 * 逐句合成时每句都要新建 TLS 并等服务器合成（1~2 秒），所以听起来"说一句停几秒"。
 * 这里改成双缓冲流水线：后台任务提前合成下句，前台只负责播放，句间不再有空档。
 */
typedef struct {
    int16_t *pcm;
    int samples;
    int rate;
    int index;
} spk_slot_t;

static spk_slot_t s_spk_slots[2];
static SemaphoreHandle_t s_spk_free;
static SemaphoreHandle_t s_spk_full;
/* The synth task only needs ~3.5 KB of its stack in practice (measured high-water
 * mark: 21,140 of 24,576 free). Keep 10 KB so it fits the fragmented internal heap
 * while music is playing (largest block can drop below 24 KB). */
#define SPK_SYNTH_STACK 10240
static volatile bool s_spk_done;
static char **s_spk_sent;
static int s_spk_n;
static volatile int s_spk_wr;
static volatile int s_spk_rd;

static void spk_synth_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_spk_free, portMAX_DELAY);
        const int i = s_spk_wr;
        if (i >= s_spk_n) {
            xSemaphoreGive(s_spk_free);
            break;
        }
        s_spk_wr = i + 1;
        int16_t *pcm = NULL;
        int samples = 0, rate = 16000;
        const bool ok = do_tts(s_spk_sent[i], &pcm, &samples, &rate);
        spk_slot_t *slot = &s_spk_slots[i % 2];
        slot->pcm = ok ? pcm : NULL;
        slot->samples = ok ? samples : 0;
        slot->rate = rate;
        slot->index = i;
        xSemaphoreGive(s_spk_full);
    }
    s_spk_done = true;
    ESP_LOGI(TAG, "spk synth exit (stack free=%u)", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    vTaskDelete(NULL);
}

static void speak_sentences(const char *text)
{
    /* 先把整段切成句子（每句 <= 约 50 个汉字），再启动流水线 */
    static char chunks[32][512];
    int n = 0;
    int cn = 0;
    const unsigned char *p = (const unsigned char *)text;
    chunks[0][0] = 0;
    while (*p != 0 && n < 32) {
        int len = 1;
        if ((*p & 0xE0) == 0xC0) len = 2;
        else if ((*p & 0xF0) == 0xE0) len = 3;
        else if ((*p & 0xF8) == 0xF0) len = 4;
        const bool punct = (len == 1 && (p[0] == '.' || p[0] == '!' || p[0] == '?' || p[0] == '\n' || p[0] == ';')) ||
                           (len == 3 && ((p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x82) ||
                                         (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x81) ||
                                         (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x9F) ||
                                         (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x9B)));
        if (cn + len < (int)sizeof(chunks[0]) - 1) {
            for (int i = 0; i < len; i++) chunks[n][cn++] = (char)p[i];
            chunks[n][cn] = 0;
        }
        p += len;
        if (punct || cn >= 400) {   /* 每块约 130 个汉字：请求更少，播放更连贯 */
            char *t = chunks[n];
            while (*t == ' ' || *t == '\n' || *t == '\r' || *t == '\t') t++;
            strip_md(t);
            if (t[0] != 0) {
                memmove(chunks[n], t, strlen(t) + 1);
                n++;
                if (n < 32) chunks[n][0] = 0;
            }
            cn = 0;
        }
    }
    if (cn > 0 && n < 32) {
        char *t = chunks[n];
        while (*t == ' ' || *t == '\n' || *t == '\r' || *t == '\t') t++;
        strip_md(t);
        if (t[0] != 0) {
            memmove(chunks[n], t, strlen(t) + 1);
            n++;
        }
    }
    if (n == 0) {
        return;
    }
    s_spk_sent = (char **)heap_caps_malloc(sizeof(char *) * n, MALLOC_CAP_SPIRAM);
    if (s_spk_sent == NULL) {
        return;
    }
    for (int i = 0; i < n; i++) {
        s_spk_sent[i] = strdup(chunks[i]);
    }
    s_spk_n = n;
    s_spk_wr = 0;
    s_spk_rd = 0;
    s_spk_done = false;
    memset(s_spk_slots, 0, sizeof(s_spk_slots));
    s_spk_free = xSemaphoreCreateCounting(2, 2);
    s_spk_full = xSemaphoreCreateCounting(2, 0);
    if (s_spk_free == NULL || s_spk_full == NULL) {
        for (int i = 0; i < n; i++) free(s_spk_sent[i]);
        heap_caps_free(s_spk_sent);
        s_spk_sent = NULL;
        return;
    }
    if (xTaskCreate(spk_synth_task, "spk_synth", SPK_SYNTH_STACK, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "spk synth task create failed (internal=%u largest=%u psram=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        for (int i = 0; i < n; i++) free(s_spk_sent[i]);
        heap_caps_free(s_spk_sent);
        s_spk_sent = NULL;
        vSemaphoreDelete(s_spk_free);
        vSemaphoreDelete(s_spk_full);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (xSemaphoreTake(s_spk_full, pdMS_TO_TICKS(30000)) != pdTRUE) {
            break;
        }
        spk_slot_t *slot = &s_spk_slots[i % 2];
        if (slot->pcm != NULL && slot->samples > 0) {
            play_resampled(slot->pcm, slot->samples, slot->rate);
            heap_caps_free(slot->pcm);
            slot->pcm = NULL;
        }
        xSemaphoreGive(s_spk_free);
    }
    /* 收尾：释放未播的合成结果 */
    for (int i = 0; i < 2; i++) {
        if (s_spk_slots[i].pcm != NULL) {
            heap_caps_free(s_spk_slots[i].pcm);
            s_spk_slots[i].pcm = NULL;
        }
    }
    /* Wait for the synth task to exit before releasing its queue/semaphores. */
    for (int w = 0; w < 300 && !s_spk_done; w++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_spk_done) {
        ESP_LOGW(TAG, "spk synth task did not exit in time");
    }
    for (int i = 0; i < n; i++) {
        free(s_spk_sent[i]);
    }
    heap_caps_free(s_spk_sent);
    s_spk_sent = NULL;
    vSemaphoreDelete(s_spk_free);
    vSemaphoreDelete(s_spk_full);
}


/* ---------------- 长按说话（push to talk） ---------------- */

#define LISTEN_MAX_SEC 60

static volatile bool s_listening;
static volatile bool s_listen_stop;
static volatile int s_listen_sec;

bool tg_l2_ai_listening(void)
{
    return s_listening;
}

/* 短按进入助手：只开页面，不录音，底部提示"长按说话"。 */
void tg_l2_ai_ui_open(void)
{
    tg_l2_ui_ai_page(1);
    tg_l2_ui_ai_state(0, 0);
    tg_l2_ui_ai_countdown(-1);
}

void tg_l2_ai_listen_stop(void)
{
    if (s_listening) {
        s_listen_stop = true;
    }
}

static void listen_task(void *arg)
{
    (void)arg;
    const int want = REC_RATE * LISTEN_MAX_SEC;
    int16_t *buf = (int16_t *)heap_caps_malloc((size_t)want * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "listen: no buffer");
        s_listening = false;
        vTaskDelete(NULL);
        return;
    }
    s_listening = true;
    s_listen_stop = false;
    s_listen_sec = 0;
    tg_l2_ui_ai_page(1);
    tg_l2_ui_ai_state(1, 0);
    tg_l2_ui_ai_countdown(LISTEN_MAX_SEC);
    const int64_t t0 = esp_timer_get_time();
    int got = 0;
    tg_l2_music_asr_begin();
    while (got < want && !s_listen_stop) {
        int chunk = want - got;
        if (chunk > 160) chunk = 160;
        const int n = tg_audio_record(buf + got, chunk);
        if (n <= 0) break;
        got += n;
        /* 每一小块都算一次峰值，让光球真正跟着说话节奏跳（之前每秒才更新一次）。 */
        int peak = 0;
        for (int i = 0; i < n; i++) {
            const int v = buf[got - n + i] < 0 ? -buf[got - n + i] : buf[got - n + i];
            if (v > peak) peak = v;
        }
        const int level = peak > 6000 ? 100 : (peak * 100 / 6000);
        tg_l2_ui_ai_state(1, level);
        const int sec = (int)((esp_timer_get_time() - t0) / 1000000);
        if (sec != s_listen_sec) {
            s_listen_sec = sec;
            const int remain = LISTEN_MAX_SEC - sec;
            tg_l2_ui_ai_countdown(remain > 0 ? remain : 0);
            tg_l2_ui_ai_touch();
        }
    }
    tg_l2_music_asr_end();
    s_listening = false;
    tg_l2_ui_ai_countdown(-1);
    ESP_LOGI(TAG, "listen: %d ms, %d samples", (int)((esp_timer_get_time() - t0) / 1000), got);
    if (got < REC_RATE / 4) {
        tg_l2_ui_ai_line("ai", "没听清，请长按后再说一次");
        tg_l2_ui_ai_state(0, 0);
        heap_caps_free(buf);
        vTaskDelete(NULL);
        return;
    }
    tg_l2_ui_ai_state(2, 0);
    normalize_pcm(buf, got);
    if (s_last_pcm != NULL) {
        heap_caps_free(s_last_pcm);
    }
    s_last_pcm = buf;
    s_last_samples = got;
    char text[512] = "";
    if (!do_asr(buf, got, text, sizeof(text))) {
        tg_l2_ui_ai_line("ai", "识别失败，检查网络后再试");
        tg_l2_ui_ai_state(0, 0);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "ASR: %s", text);
    tg_l2_ui_ai_line("user", text);
    if (!load_config()) {
        tg_l2_ui_ai_line("ai", "还没配置 API key");
        tg_l2_ui_ai_state(0, 0);
        vTaskDelete(NULL);
        return;
    }
    ensure_time();
    char *answer = chat_with_tools(text);
    if (answer == NULL || answer[0] == 0) {
        tg_l2_ui_ai_line("ai", "（没有回答）");
        tg_l2_ui_ai_state(0, 0);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "AI: %s", answer);
    tg_l2_ui_ai_line("ai", answer);
    tg_l2_ui_ai_state(3, 0);
    speak_sentences(answer);
    free(answer);
    tg_l2_ui_ai_state(0, 0);
    tg_l2_ui_ai_touch();
    vTaskDelete(NULL);
}

void tg_l2_ai_listen_start(void)
{
    if (s_listening) {
        return;
    }
    if (xTaskCreate(listen_task, "ai_listen", 24576, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "listen task create failed");
    }
}

/* 导出最后一次录音为 WAV（HTTP /wav 用）。 */
int tg_l2_ai_last_wav(uint8_t *out, int cap)
{
    if (s_last_pcm == NULL || s_last_samples <= 0) {
        return 0;
    }
    const int data_bytes = s_last_samples * 2;
    if (cap < data_bytes + 44) {
        return 0;
    }
    const uint32_t riff = 36 + data_bytes, rate = REC_RATE, byte_rate = REC_RATE * 2;
    const uint32_t fmt_len = 16, data_len = data_bytes;
    const uint16_t fmt = 1, ch = 1, bits = 16, align = 2;
    uint8_t *h = out;
    memcpy(h, "RIFF", 4); memcpy(h + 4, &riff, 4);
    memcpy(h + 8, "WAVEfmt ", 8); memcpy(h + 16, &fmt_len, 4);
    memcpy(h + 20, &fmt, 2); memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &rate, 4); memcpy(h + 28, &byte_rate, 4);
    memcpy(h + 32, &align, 2); memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &data_len, 4);
    memcpy(h + 44, s_last_pcm, data_bytes);
    return 44 + data_bytes;
}

/* HTTP /cmd?cmd=aiask <文本>：跳过录音和 ASR，直接跑一轮对话（联调用）。 */
void tg_l2_ai_ask_async(const char *text)
{
    if (text == NULL || text[0] == 0) {
        return;
    }
    char *copy = strdup(text);
    if (copy == NULL) {
        return;
    }
    if (xTaskCreate(ask_task, "ai_ask", 24576, copy, 5, NULL) != pdPASS) {
        free(copy);
        ESP_LOGE(TAG, "ask task create failed");
    }
}

void tg_l2_ai_start(void)
{
    tg_l2_music_init();
    /* PC 传话链路：后台发现电脑桥接并处理 pc_delegate 任务（参照眼镜 pc_link） */
    if (xTaskCreate(pc_link_task, "pc_link", 16384, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "pc link task create failed");
    }

    load_config();
    ESP_LOGI(TAG, "assistant ready (button starts a turn)");
}
