/*
 * tg_assistant - the voice assistant, implemented in C.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * Why this exists in C:
 *   The assistant is a system application. It outranks every app, it owns the audio
 *   path, and it is the largest component in the system. System code here is C only;
 *   the MicroPython container is for third party apps. The whole turn - chime,
 *   recording, transcription, streaming chat, streaming speech - runs in one FreeRTOS
 *   task in this file, with no container involvement.
 *
 * The pieces that already existed and are reused: tg_audio for the codec (recording
 * with silence detection, resampling playback, the chime) and tg_kws for the wake word.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_crt_bundle.h"
#include "../tg_paths.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_tls.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_sntp.h"
#include "time.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"

#include "tg_assistant.h"
#include "tg_devmgr.h"
#include "../tg_vision/tg_vision.h"
#include "../tg_sr/tg_sr.h"
#include "../tg_shell/tg_shell.h"

#include "tg_audio.h"

static const char *TAG = "tg_ai";

/* ---------------------------------------------------------------- tunables */
#define AI_HOST          "api.deepseek.com"
/* One extra tool: the device table the glasses synchronise from the computer. The glasses cannot register devices
 * themselves, so this reads what the desktop owns. */
#define AI_TOOL_IOT "{\"type\":\"function\",\"function\":{\"name\":\"iot_query\",\"description\":\"List the IoT devices registered on the computer and synchronised to the glasses. Use it when the wearer asks what devices exist, how many there are, or whether something can be controlled.\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}}"
#define AI_TOOL_IOT_CTL "{\"type\":\"function\",\"function\":{\"name\":\"iot_control\",\"description\":\"Send a command to an IoT device by name, for example to take off, land or turn something on. Use the device names from iot_query. The command is forwarded to the computer that owns the device.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"device\":{\"type\":\"string\",\"description\":\"device name as listed by iot_query\"},\"command\":{\"type\":\"string\",\"description\":\"command text, for example 起飞 or 降落\"}},\"required\":[\"device\",\"command\"]}}}},"
#define AI_TOOL_PC "{\"type\":\"function\",\"function\":{\"name\":\"pc_delegate\",\"description\":\"Hand a task to the desktop agent when it needs the computer: browsing, downloading, handling files there, or anything the glasses cannot do alone. The answer comes back to the glasses.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"string\",\"description\":\"what the computer should do, in the wearer words\"}},\"required\":[\"task\"]}}}}"
#define AI_CFG_PATH      TG_FILE_CONFIG
#define AI_CTX_PATH      TG_FILE_AI_CTX

#define AI_REPLY_CAP     (12 * 1024)      /* one answer, UTF-8 */
#define AI_CTX_CAP       (6 * 1024)       /* conversation kept on the card */
#define AI_CTX_SEND_CHARS 2000            /* history actually sent per request */
#define AI_JSON_CAP      (320 * 1024)     /* one request body: a full 800x800 JPEG */
/* ---- TTS：流式 PCM 边收边播（DeepSeek /v1/tools/tts 支持 format=pcm 流式响应）----
 * 服务端首字节约 1 秒返回且与文本长度基本无关（PC 实测 800 字首字节 1.3 s，生成约 7 倍实时），
 * 所以长文本不用等整段下载：按字数把文本切成 50 字一段（用户要求），
 * 每段用 HTTP 响应流式 PCM 直接写进环形缓冲播放；段间靠环形缓冲预取衔接。 */
#define AI_TTS_FIRST_CHARS 50
#define AI_TTS_CHUNK_CHARS 50
#define AI_PCM_RING_BYTES (256 * 1024)    /* ~5.4 s @ 24 kHz mono s16, PSRAM */
#define AI_TTS_MAX_AUDIO   (5 * 1024 * 1024)   /* 旧下载函数保留的兼容宏，不再限制流式播放 */
#define AI_ASK_CAP       1024

#define AI_REC_FIRST_MS  9000            /* safety net only: the VAD ends the turn */
#define AI_REC_NEXT_MS   8000
#define AI_TASK_STACK    (28 * 1024)   /* mbedtls handshake + CA bundle */

/* ------------------------------------------------------------------ state */
static volatile tg_ai_state_t s_state = TG_AI_IDLE;
static volatile bool s_cancel;
static volatile bool s_running;
static volatile bool s_page_visible;

static char *s_reply;                     /* AI_REPLY_CAP, PSRAM */
static size_t s_reply_len;
static volatile uint32_t s_reply_ver;

static char *s_ctx;                       /* AI_CTX_CAP, PSRAM, "u|text\na|text\n" */
static size_t s_ctx_len;

static char *s_json;                      /* AI_JSON_CAP, PSRAM, request body */
static char s_ask[AI_ASK_CAP];

static char s_key[128];
static char s_base[128];
/* The endpoint is configuration, not a compile-time constant: the phone hands over a base URL and the transport has
 * to talk to that host. AI_HOST is only the last-resort default when nothing was stored. */
static char s_host[64];
static char s_voice[32];
static char s_model[32];

static TaskHandle_t s_task;
static char s_say[512];          /* text queued with tg_ai_say() */
static char s_ask_text[512];     /* text queued with tg_ai_ask() */
static volatile bool s_listen_once;   /* skip the chime gate, listen right away */
static volatile bool s_barge;         /* stop speaking and listen again */

/* Last turn's outcome, read by the portal: without it a failed turn is invisible from
 * the PC (the reason was only in the log, and opening the serial port resets the board). */
static volatile int s_diag_got;
/* Set when the model's open_app call actually put an application on the screen. The turn
 * ends after the sentence is spoken: listening again here produced a second round that
 * heard nothing and printed 没听清 while the wearer was already looking at the app. */
static volatile bool s_opened_app;
/* The application the model asked for, opened only once this turn has completely finished.
 * Opening it in the middle of the turn started a Python application on the interpreter task
 * while this task was still speaking and writing its context to the card, and that concurrency
 * ended in mp_call_function_n_kw reading address 0x0A and resetting the board. */
static char s_open_when_done[40];
/* Where a turn's time goes. The wearer asked whether the wait is the microphone or the
 * model, and only measurement answers that: record_ms is the microphone window, asr_ms the
 * speech service, first_ms the model's first token, llm_ms the whole model request. */
static volatile int s_diag_rec_ms;
static volatile int s_diag_asr_ms;
static volatile int s_diag_first_ms;
static volatile int s_diag_llm_ms;
/* Function the last stream asked for, if any (set by post_sse, consumed by do_chat). */
static char s_tool_pending[32];
static char s_tool_args[96];   /* raw JSON arguments of the pending tool call */
/* Set when the wearer armed the camera with a forward gesture: the next question
 * carries a photo, so one model call is enough. */
static volatile int s_attach_photo;


static volatile int s_diag_asr;
static volatile int s_diag_err;      /* 1 tls, 2 http, 3 empty text, 4 chat, 5 tts */
static volatile int s_diag_reply;
static volatile int s_diag_tls;
static volatile int s_diag_tts_ms;    /* how long the playback actually took */
static volatile int s_diag_tts_bytes;
static volatile int s_diag_tts_rate;    /* rate parsed from the WAV header */
static volatile int s_diag_codec_rate;
static volatile int s_diag_rec_peak;
static volatile int s_diag_rec_mean;
static volatile int s_diag_vad_floor;
static volatile int s_diag_vad_thr;
static char s_tts_err[128];      /* body of a failed TTS response */

/* The shell owns the page and the wrapping; these are the calls into it. */
extern void tg_shell_ai_update(int state, const char *text);
extern void tg_shell_ai_close(void);

/* --------------------------------------------------------------- utilities */
static void *psram_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = malloc(n);                    /* fall back to internal RAM */
    }
    return p;
}

static int log2i(uint32_t v)
{
    int n = 0;
    while (v > 1) {
        v >>= 1;
        n++;
    }
    return n;
}

/* Append UTF-8 for a code point (used when decoding \uXXXX in the stream). */
static int utf8_put(char *dst, size_t cap, size_t *len, uint32_t cp)
{
    char tmp[4];
    int n;
    if (cp < 0x80) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        tmp[0] = (char)(0xC0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        tmp[0] = (char)(0xE0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        tmp[0] = (char)(0xF0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (*len + (size_t)n >= cap) {
        return 0;
    }
    memcpy(dst + *len, tmp, (size_t)n);
    *len += (size_t)n;
    return n;
}

static void reply_reset(void)
{
    s_reply_len = 0;
    if (s_reply != NULL) {
        s_reply[0] = 0;
    }
    s_reply_ver++;
}

static void reply_append(const char *s, size_t n)
{
    if (s_reply == NULL || s_reply_len + n + 1 >= AI_REPLY_CAP) {
        return;
    }
    memcpy(s_reply + s_reply_len, s, n);
    s_reply_len += n;
    s_reply[s_reply_len] = 0;
    s_reply_ver++;
}

/* JSON string body escaping for the user's question and the stored turns. */
static size_t json_escape(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p != 0; p++) {
        /* Control bytes are dropped: the service rejects a body that contains them, and the
         * SSE decoder can leave one behind when a token is split across two reads. */
        if (*p < 0x20 && *p != '\n' && *p != '\t') {
            continue;
        }
        char tmp[8];
        int len = 0;
        switch (*p) {
            case '"':  len = snprintf(tmp, sizeof(tmp), "\\\""); break;
            case '\\': len = snprintf(tmp, sizeof(tmp), "\\\\"); break;
            case '\n': len = snprintf(tmp, sizeof(tmp), "\\n"); break;
            case '\r': len = snprintf(tmp, sizeof(tmp), "\\r"); break;
            case '\t': len = snprintf(tmp, sizeof(tmp), "\\t"); break;
            default:
                if (*p < 0x20) {
                    len = snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
                } else {
                    tmp[0] = (char)*p;
                    len = 1;
                }
                break;
        }
        if (n + (size_t)len >= cap) {
            break;
        }
        memcpy(dst + n, tmp, (size_t)len);
        n += (size_t)len;
    }
    if (cap > 0) {
        dst[n < cap ? n : cap - 1] = 0;
    }
    return n;
}

/* --------------------------------------------------------------- config */
/* Read one string field out of the portal's JSON without bringing in a parser. */
static bool json_field(const char *json, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (p == NULL) {
        return false;
    }
    p = strchr(p + strlen(pat), ':');
    if (p == NULL) {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t n = 0;
    while (*p != 0 && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1] != 0) {
            p++;
        }
        out[n++] = *p++;
    }
    out[n] = 0;
    return n > 0;
}

/* The key lives in NVS. The C stdio layer cannot see the FAT mount (this port does not
 * enable the POSIX VFS), and system configuration belongs in NVS anyway; the phone
 * configures it through the portal. */

/* "https://api.example.com/v1" -> "api.example.com". Plain http is accepted so a local gateway can be used. */
static void host_from_base(void)
{
    const char *p = s_base;
    const char *sep = strstr(p, "://");
    if (sep != NULL) {
        p = sep + 3;
    }
    size_t o = 0;
    while (*p != 0 && *p != '/' && *p != ':' && o + 1 < sizeof(s_host)) {
        s_host[o++] = *p++;
    }
    s_host[o] = 0;
    if (s_host[0] == 0) {
        snprintf(s_host, sizeof(s_host), "%s", AI_HOST);
    }
}

static bool config_load(void)
{
    s_key[0] = 0;
    snprintf(s_base, sizeof(s_base), "https://%s", AI_HOST);
    snprintf(s_host, sizeof(s_host), "%s", AI_HOST);
    snprintf(s_voice, sizeof(s_voice), "stella");
    snprintf(s_model, sizeof(s_model), "deepseek-flash");

    nvs_handle_t h;
    if (nvs_open("tgos_ai", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no tgos_ai namespace yet");
        return false;
    }
    size_t n = sizeof(s_key);
    if (nvs_get_str(h, "key", s_key, &n) != ESP_OK) {
        s_key[0] = 0;
    }
    n = sizeof(s_voice);
    if (nvs_get_str(h, "voice", s_voice, &n) != ESP_OK) {
        snprintf(s_voice, sizeof(s_voice), "stella");
    }
    n = sizeof(s_model);
    if (nvs_get_str(h, "model", s_model, &n) != ESP_OK) {
        snprintf(s_model, sizeof(s_model), "deepseek-flash");
    }
    char base[128];
    n = sizeof(base);
    if (nvs_get_str(h, "base", base, &n) == ESP_OK && base[0] != 0) {
        snprintf(s_base, sizeof(s_base), "%s", base);
    }
    nvs_close(h);
    host_from_base();
    ESP_LOGI(TAG, "config: key %s, host %s, model %s",
             s_key[0] ? "present" : "MISSING", s_host, s_model);
    return s_key[0] != 0;
}

/* Called by the portal when the phone saves the assistant settings. */

/* True when the key, the endpoint and the model are all present. The shell shows a hint on the assistant page when
 * this is false, instead of letting the wearer speak into a device that cannot answer. */
bool tg_ai_config_ready(void)
{
    /* The key lives on the SD card, which is mounted a few seconds after boot: the first wake can land before that
     * load happened, and reporting "not configured" then showed the "set the AI key" toast on every single wake.
     * Load lazily here so the answer reflects the card rather than the init order. */
    if (s_key[0] == 0 || s_base[0] == 0 || s_model[0] == 0) {
        config_load();
    }
    return s_key[0] != 0 && s_base[0] != 0 && s_model[0] != 0;
}

bool tg_ai_set_config(const char *key, const char *voice, const char *base, const char *model)
{
    nvs_handle_t h;
    if (nvs_open("tgos_ai", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = true;
    if (key != NULL) {
        ok = nvs_set_str(h, "key", key) == ESP_OK;
    }
    if (voice != NULL && voice[0] != 0) {
        nvs_set_str(h, "voice", voice);
    }
    if (base != NULL && base[0] != 0) {
        nvs_set_str(h, "base", base);
    }
    if (model != NULL && model[0] != 0) {
        nvs_set_str(h, "model", model);
    }
    ok = (nvs_commit(h) == ESP_OK) && ok;
    nvs_close(h);
    /* apply now so the next question uses the new endpoint without a reboot */
    config_load();
    ESP_LOGI(TAG, "config saved: %s", ok ? "yes" : "no");
    return ok;
}

/* -------------------------------------------------------------- context */
/* The conversation is kept on the card between turns of one session and deleted when
 * the session ends: it must not cost memory, and the card space is worth reclaiming. */
static void ctx_clear_file(void)
{
    remove(AI_CTX_PATH);
}

/* Called by the shell when the assistant page is left: the conversation must not leak
 * into the next session, and the card space goes back to recordings. */
void tg_ai_forget(void)
{
    ctx_clear_file();
    s_ctx_len = 0;
    if (s_ctx != NULL) {
        s_ctx[0] = 0;
    }
}

static void ctx_load(void)
{
    s_ctx_len = 0;
    if (s_ctx != NULL) {
        s_ctx[0] = 0;
    }
    FILE *f = fopen(AI_CTX_PATH, "rb");
    if (f == NULL) {
        return;
    }
    const size_t n = fread(s_ctx, 1, AI_CTX_CAP - 1, f);
    fclose(f);
    s_ctx[n] = 0;
    s_ctx_len = n;
}

/* Device-side events (tool success, tool failure, errors) are part of the conversation
 * too: without them the model has no idea a tool ran, and the next turn contradicts
 * what the screen has just told the wearer. Stored with role 's'. */
static void ctx_add(char role, const char *text);
static void ctx_add_event(const char *text)
{
    ctx_add('s', text);
}

static void ctx_add(char role, const char *text)
{
    if (s_ctx == NULL) {
        return;
    }
    /* keep the newest turns when the file would grow past its cap */
    while (s_ctx_len + strlen(text) + 8 >= AI_CTX_CAP && s_ctx_len > 0) {
        char *nl = strchr(s_ctx, '\n');
        if (nl == NULL) {
            s_ctx_len = 0;
            break;
        }
        const size_t drop = (size_t)(nl - s_ctx) + 1;
        memmove(s_ctx, s_ctx + drop, s_ctx_len - drop + 1);
        s_ctx_len -= drop;
    }
    const int n = snprintf(s_ctx + s_ctx_len, AI_CTX_CAP - s_ctx_len, "%c|%s\n", role, text);
    if (n > 0) {
        s_ctx_len += (size_t)n;
    }

    FILE *f = fopen(AI_CTX_PATH, "wb");
    if (f != NULL) {
        fwrite(s_ctx, 1, s_ctx_len, f);
        fclose(f);
    }
}

/* ----------------------------------------------------------- TLS helpers */
typedef struct {
    esp_tls_t *tls;
} conn_t;

/* Certificate verification checks the validity dates, and a board without NTP thinks it
 * is 1970, so every handshake failed with a verification error. Sync once before the
 * first connection; the correct clock is useful to the rest of the system anyway. */
static void ensure_time(void)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year + 1900 >= 2024) {
        return;
    }
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "pool.ntp.org");
    esp_sntp_init();
    for (int i = 0; i < 80; i++) {          /* up to 8 s */
        if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    now = time(NULL);
    localtime_r(&now, &tm_now);
    ESP_LOGI(TAG, "time %04d-%02d-%02d %02d:%02d", tm_now.tm_year + 1900,
             tm_now.tm_mon + 1, tm_now.tm_mday, tm_now.tm_hour, tm_now.tm_min);
}

/* One TLS connection to the service, retried twice.

 * A turn opens three connections in a row (speech to text, chat, speech synthesis) and from
 * the second turn on the third one sometimes failed outright with no HTTP status at all: the
 * socket or the TLS session from the previous request had not been released yet. A short
 * retry costs nothing when it succeeds and turns a lost answer into a spoken one.
 */
static bool conn_open(conn_t *c)
{
    ensure_time();
    /* CONFIG_ESP_TLS_INSECURE + SKIP_SERVER_CERT_VERIFY: the chain check fails against
     * the bundled roots even with the clock correct, so the CA bundle is not attached and
     * the transport is only encrypted. See the note in sdkconfig. */
    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = NULL,
        .skip_common_name = true,
        .timeout_ms = 20000,
    };
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(250 * attempt));
            if (s_cancel) {
                return false;
            }
        }
        c->tls = esp_tls_init();
        if (c->tls == NULL) {
            continue;
        }
        const int rc = esp_tls_conn_new_sync(s_host, strlen(s_host), 443, &cfg, c->tls);
        if (rc == 1) {
            /* Close with RST so the socket is released at once. With ordinary closes the
             * TIME_WAIT entries piled up until the third request of a turn could not get a
             * socket at all, which is why only the first turn ever spoke. */
            int fd = -1;
            if (esp_tls_get_conn_sockfd(c->tls, &fd) == ESP_OK && fd >= 0) {
                struct linger lg = { .l_onoff = 1, .l_linger = 0 };
                setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            }
            return true;
        }
        esp_tls_error_handle_t eh = NULL;
        int esp_code = 0;
        int flags = 0;
        if (esp_tls_get_error_handle(c->tls, &eh) == ESP_OK && eh != NULL) {
            esp_tls_get_and_clear_last_error(eh, &esp_code, &flags);
        }
        /* esp_tls returns a small code; the mbedtls one says what actually failed.
         * -0x2700 is certificate verification, -0x6c00 is a socket/connection fault. */
        s_diag_tls = esp_code != 0 ? esp_code : rc * 1000;
        ESP_LOGW(TAG, "tls attempt %d failed rc=%d esp=%d flags=%d", attempt, rc, esp_code,
                 flags);
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
    }
    return false;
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
    const char *p = (const char *)data;
    while (len > 0) {
        const ssize_t n = esp_tls_conn_write(c->tls, p, len);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool conn_write_str(conn_t *c, const char *s)
{
    return conn_write_all(c, s, strlen(s));
}

/* Read bytes until the header block ends; returns the body bytes already in `buf`. */
static int conn_read_headers(conn_t *c, char *buf, size_t cap, int *status, bool *chunked)
{
    size_t n = 0;
    *status = 0;
    *chunked = false;
    while (n + 1 < cap) {
        const ssize_t got = esp_tls_conn_read(c->tls, buf + n, cap - 1 - n);
        if (got <= 0) {
            break;
        }
        n += (size_t)got;
        buf[n] = 0;
        char *end = strstr(buf, "\r\n\r\n");
        if (end != NULL) {
            const size_t head_len = (size_t)(end - buf) + 4;
            if (strncmp(buf, "HTTP/", 5) == 0) {
                const char *sp = strchr(buf, ' ');
                if (sp != NULL) {
                    *status = atoi(sp + 1);
                }
            }
            if (strstr(buf, "Transfer-Encoding: chunked") != NULL ||
                strstr(buf, "transfer-encoding: chunked") != NULL) {
                *chunked = true;
            }
            /* keep any body bytes that came with the headers */
            const size_t rest = n - head_len;
            if (rest > 0) {
                memmove(buf, buf + head_len, rest);
            }
            return (int)rest;
        }
    }
    return -1;
}

/* memmem() is not available here (it needs _GNU_SOURCE), so find the CRLF by hand. */
static char *find_crlf(const char *buf, size_t len)
{
    for (size_t i = 0; i + 1 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n') {
            return (char *)(buf + i);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------- requests */
typedef void (*sse_cb_t)(const char *delta, size_t len, void *user);

/* POST `body` (already JSON) and parse the SSE stream, handing each token to cb. */
static bool post_sse(conn_t *c, const char *path, const char *body, size_t body_len,
                     sse_cb_t cb, void *user, const char **out_free)
{
    (void)out_free;
    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "POST %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
             "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
             "Accept: text/event-stream\r\nContent-Length: %u\r\n\r\n",
             path, s_host, s_key, (unsigned)body_len);
    if (!conn_write_str(c, hdr) || !conn_write_all(c, body, body_len)) {
        return false;
    }

    EXT_RAM_BSS_ATTR static char buf[3072];
    int status = 0;
    bool chunked = false;
    int have = conn_read_headers(c, buf, sizeof(buf), &status, &chunked);
    if (have < 0 || status != 200) {
        ESP_LOGE(TAG, "chat http %d", status);
        s_diag_reply = 100 + status;
        return false;
    }

    EXT_RAM_BSS_ATTR static char line[2048];
    size_t line_len = 0;
    int left = have;
    while (true) {
        if (s_cancel) {
            return false;
        }
        char *data = buf;
        int n = left;
        if (n == 0) {
            const ssize_t got = esp_tls_conn_read(c->tls, buf, sizeof(buf));
            if (got <= 0) {
                break;
            }
            n = (int)got;
        } else {
            left = 0;
        }
        for (int i = 0; i < n; i++) {
            const char ch = data[i];
            if (ch == '\n') {
                line[line_len] = 0;
                if (line_len > 5 && strncmp(line, "data:", 5) == 0) {
                    const char *payload = line + 5;
                    while (*payload == ' ') {
                        payload++;
                    }
                    if (strcmp(payload, "[DONE]") == 0) {
                        return true;
                    }
                    /* A function the model wants to call arrives in this same stream. */
                    if (strstr(payload, "\"tool_calls\"") != NULL) {
                        const char *ta = strstr(payload, "\"arguments\":\"");
                        if (ta != NULL) {
                            ta += 13;
                            size_t ka = 0;
                            while (*ta != 0 && *ta != (char)34 && ka + 1 < sizeof(s_tool_args)) {
                                if (*ta == (char)92 && ta[1] != 0) {
                                    /* The arguments arrive as an escaped JSON string:
                                     * "{\"level\":30}", so the inner quote must not end the copy. */
                                    ta++;
                                    s_tool_args[ka++] = *ta++;
                                    continue;
                                }
                                s_tool_args[ka++] = *ta++;
                            }
                            s_tool_args[ka] = 0;
                        }
                        const char *tn = strstr(payload, "\"name\":\"");
                        if (tn != NULL) {
                            tn += 8;
                            size_t k = 0;
                            while (*tn != 0 && *tn != (char)34 &&
                                   k + 1 < sizeof(s_tool_pending)) {
                                s_tool_pending[k++] = *tn++;
                            }
                            s_tool_pending[k] = 0;
                        }
                    }

                    /* {"choices":[{"delta":{"content":"..."}}]} */
                    const char *p = strstr(payload, "\"content\":\"");
                    if (p != NULL) {
                        p += 11;
                        char piece[1024];
                        size_t plen = 0;
                        while (*p != 0 && *p != '"') {
                            if (*p == '\\' && p[1] != 0) {
                                p++;
                                if (*p == 'n') {
                                    piece[plen++] = '\n';
                                } else if (*p == 't') {
                                    piece[plen++] = '\t';
                                } else if (*p == 'u' && plen + 4 < sizeof(piece)) {
                                    char hex[5] = { p[1], p[2], p[3], p[4], 0 };
                                    const uint32_t cp = (uint32_t)strtoul(hex, NULL, 16);
                                    size_t dummy = 0;
                                    char tmp[4];
                                    if (cp < 0x80) {
                                        tmp[0] = (char)cp;
                                        dummy = 1;
                                    } else if (cp < 0x800) {
                                        tmp[0] = (char)(0xC0 | (cp >> 6));
                                        tmp[1] = (char)(0x80 | (cp & 0x3F));
                                        dummy = 2;
                                    } else {
                                        tmp[0] = (char)(0xE0 | (cp >> 12));
                                        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                        tmp[2] = (char)(0x80 | (cp & 0x3F));
                                        dummy = 3;
                                    }
                                    if (plen + dummy < sizeof(piece)) {
                                        memcpy(piece + plen, tmp, dummy);
                                        plen += dummy;
                                    }
                                    p += 4;
                                } else {
                                    piece[plen++] = *p;
                                }
                                p++;
                            } else {
                                if (plen + 1 < sizeof(piece)) {
                                    piece[plen++] = *p;
                                }
                                p++;
                            }
                        }
                        if (plen > 0) {
                            cb(piece, plen, user);
                        }
                    }
                }
                line_len = 0;
            } else if (ch == '\r') {
                /* ignore */
            } else if (line_len + 1 < sizeof(line)) {
                line[line_len++] = ch;
            }
        }
    }
    return true;
}

/* Read a chunked body and hand each piece to the callback. Returns false on error. */
typedef bool (*sink_cb_t)(const char *data, size_t len, void *user);

/* Read from the TLS stream, waiting while the peer is still producing. The synthesis is
 * streamed as it is generated, and a plain read returns 0 or a want-read error in the gaps;
 * treating that as end of stream cut every spoken answer down to the first two reads. */
static ssize_t stream_read_wait(conn_t *c, char *buf, size_t cap, int total_wait_ms)
{
    int waited = 0;
    for (;;) {
        if (s_cancel) {
            return -2;
        }
        const ssize_t got = esp_tls_conn_read(c->tls, buf, cap);
        if (got > 0) {
            return got;
        }
        if (waited >= total_wait_ms) {
            return got;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }
}

static bool read_chunked(conn_t *c, int initial, char *buf, size_t cap, bool chunked,
                         sink_cb_t sink, void *user, bool *complete)
{
    char *pending = buf;
    size_t have = (size_t)initial;
    size_t cap_used = 0;
    (void)cap_used;
    if (complete != NULL) {
        *complete = false;
    }

    if (!chunked) {
        ESP_LOGW(TAG, "tts body: NOT chunked, initial=%u", (unsigned)have);
        if (have > 0 && !sink(pending, have, user)) {
            return false;
        }
        while (true) {
            if (s_cancel) {
                return false;
            }
            const ssize_t got = stream_read_wait(c, buf, cap, 8000);
            if (got == -2) {
                return false;
            }
            if (got <= 0) {
                ESP_LOGW(TAG, "tts body: raw read end got=%d", (int)got);
                if (complete != NULL) {
                    *complete = (got == 0);
                }
                break;
            }
            if (!sink(buf, (size_t)got, user)) {
                return false;
            }
        }
        return true;
    }

    /* chunked: sizes are hex lines, data follows, terminated by a zero chunk */
    size_t pos = 0;
    while (true) {
        if (s_cancel) {
            return false;
        }
        /* find a complete size line */
        if (have < 8) {
            const ssize_t got = stream_read_wait(c, pending + have, cap - have, 8000);
            if (got == -2) {
                return false;
            }
            if (got <= 0) {
                ESP_LOGW(TAG, "tts body: size-line stall got=%d have=%u", (int)got, (unsigned)have);
                break;
            }
            have += (size_t)got;
        }
        char *crlf = find_crlf(pending, have);
        while (crlf == NULL) {
            if (have + 64 >= cap) {
                break;
            }
            const ssize_t got = stream_read_wait(c, pending + have, cap - have, 15000);
            if (got == -2) {
                return false;
            }
            if (got <= 0) {
                ESP_LOGW(TAG, "stream ended with %u bytes pending", (unsigned)have);
                break;
            }
            have += (size_t)got;
            crlf = find_crlf(pending, have);
        }
        if (crlf == NULL) {
            break;
        }
        char size_txt[16];
        size_t slen = (size_t)(crlf - pending);
        if (slen >= sizeof(size_txt)) {
            slen = sizeof(size_txt) - 1;
        }
        memcpy(size_txt, pending, slen);
        size_txt[slen] = 0;
        char *semi = strchr(size_txt, ';');
        if (semi != NULL) {
            *semi = 0;
        }
        const size_t size = (size_t)strtoul(size_txt, NULL, 16);
        if (size == 0) {
            if (complete != NULL) {
                *complete = true;
            }
            break;
        }
        size_t consumed = (size_t)(crlf - pending) + 2;
        memmove(pending, pending + consumed, have - consumed);
        have -= consumed;
        pos = 0;
        while (pos < size) {
            if (have == 0) {
                /* Inside a chunk the peer may pause between TLS records; a bare read that
                 * returns zero there ended the stream silently, and the spoken answer was
                 * cut down to whatever had arrived. Wait for it instead. */
                const ssize_t got = stream_read_wait(c, pending, cap, 8000);
                if (got == -2) {
                    return false;
                }
                if (got <= 0) {
                    ESP_LOGW(TAG, "chunk ended early: %u of %u bytes got=%d", (unsigned)pos,
                             (unsigned)size, (int)got);
                    return true;
                }
                have = (size_t)got;
            }
            size_t take = size - pos;
            if (take > have) {
                take = have;
            }
            if (!sink(pending, take, user)) {
                return false;
            }
            pos += take;
            memmove(pending, pending + take, have - take);
            have -= take;
        }
        /* trailing CRLF after the chunk */
        while (have < 2) {
            const ssize_t got = stream_read_wait(c, pending + have, cap - have, 3000);
            if (got <= 0) {
                ESP_LOGW(TAG, "chunk trailer end got=%d have=%u", (int)got, (unsigned)have);
                return false;
            }
            have += (size_t)got;
        }
        memmove(pending, pending + 2, have - 2);
        have -= 2;
    }
    return true;
}

/* ------------------------------------------------------------------- ASR */
static bool do_asr(const char *pcm, size_t pcm_len, char *out, size_t out_cap)
{
    conn_t c = { 0 };
    if (!conn_open(&c)) {
        return false;
    }

    const char *boundary = "tgosboundary";
    char head[256];
    snprintf(head, sizeof(head),
             "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"q.wav\"\r\n"
             "Content-Type: audio/wav\r\n\r\n", boundary);
    char wav[44];
    const uint32_t data_len = (uint32_t)pcm_len;
    const uint32_t riff_len = 36 + data_len;
    memcpy(wav, "RIFF", 4);
    memcpy(wav + 4, &riff_len, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    const uint32_t fmt_len = 16;
    const uint16_t fmt = 1, ch = 1, bits = 16, block_align = 2;
    const uint32_t rate = 16000, byte_rate = 32000;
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

    bool ok = conn_write_str(&c, hdr) && conn_write_str(&c, head) &&
              conn_write_all(&c, wav, 44);
    if (!ok) {
        s_diag_err = 1;
    }
    if (ok) {
        size_t off = 0;
        while (off < pcm_len) {
            size_t n = pcm_len - off;
            if (n > 8192) {
                n = 8192;
            }
            if (!conn_write_all(&c, pcm + off, n)) {
                ok = false;
                break;
            }
            off += n;
        }
    }
    if (ok) {
        ok = conn_write_all(&c, tail, (size_t)tail_len);
    }

    EXT_RAM_BSS_ATTR static char buf[3072];
    int status = 0;
    bool chunked = false;
    int have = 0;
    if (ok) {
        have = conn_read_headers(&c, buf, sizeof(buf), &status, &chunked);
        ok = (have >= 0 && status == 200);
        if (!ok) {
            ESP_LOGE(TAG, "asr http %d", status);
            s_diag_asr = 100 + status;     /* visible in /ctl: 100 = no response */
        }
    }

    if (ok) {
        char body[1024];
        size_t blen = 0;
        if (have > 0) {
            blen = (size_t)have < sizeof(body) - 1 ? (size_t)have : sizeof(body) - 1;
            memcpy(body, buf, blen);
        }
        while (blen + 1 < sizeof(body)) {
            const ssize_t got = esp_tls_conn_read(c.tls, body + blen, sizeof(body) - 1 - blen);
            if (got <= 0) {
                break;
            }
            blen += (size_t)got;
        }
        body[blen] = 0;
        if (!json_field(body, "text", out, out_cap)) {
            out[0] = 0;
        }
        ok = out[0] != 0;
    }

    conn_close(&c);
    return ok;
}

/* ------------------------------------------------------------------- TTS */
typedef struct {
    char carry;             /* a byte split across chunks */
    bool has_carry;
    size_t played;
    unsigned char hdr[44];  /* WAV header, filled across chunks */
    size_t hdr_have;
    uint32_t rate;          /* the rate the service actually used */
} play_ctx_t;

static bool tts_sink(const char *data, size_t len, void *user)
{
    play_ctx_t *p = (play_ctx_t *)user;
    if (s_cancel || s_barge) {
        return false;                       /* the wearer spoke over the answer */
    }

    /* A WAV response carries its own sample rate, so playback never assumes one: asking
     * for raw pcm and assuming 24 kHz is what made the answer sound slow and quiet. */
    if (p->hdr_have < sizeof(p->hdr)) {
        size_t take = sizeof(p->hdr) - p->hdr_have;
        if (take > len) {
            take = len;
        }
        memcpy(p->hdr + p->hdr_have, data, take);
        p->hdr_have += take;
        data += take;
        len -= take;
        if (p->hdr_have < sizeof(p->hdr)) {
            return true;
        }
        uint32_t rate = 0;
        memcpy(&rate, p->hdr + 24, 4);
        if (rate < 8000 || rate > 48000) {
            rate = 24000;
        }
        p->rate = rate;
        ESP_LOGI(TAG, "tts rate %u", (unsigned)rate);
    }
    if (p->rate == 0) {
        return true;
    }
    EXT_RAM_BSS_ATTR static char buf[8192];
    size_t n = len;
    if (p->has_carry) {
        buf[0] = p->carry;
        const size_t take = (n > sizeof(buf) - 1) ? sizeof(buf) - 1 : n;
        memcpy(buf + 1, data, take);
        n = take + 1;
        data = buf;
        p->has_carry = false;
    }
    if (n & 1) {
        p->carry = data[n - 1];
        p->has_carry = true;
        n--;
    }
    if (n > 0) {
        const int wrote = tg_audio_play_rate((const int16_t *)data, (int)(n / 2), (int)p->rate);
        if (wrote > 0) {
            p->played += (size_t)wrote;
        }
    }
    return true;
}

/* ---- TTS 下载：按实际大小动态分配 PSRAM 缓冲区（不再固定 2 MB，也不再整段复制）----
 * 单段上限 AI_TTS_MAX_AUDIO：32 MB PSRAM 上两槽 + 播放余量都够，超限就安全失败。 */
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    uint32_t rate;
    bool bad;
    unsigned char hdr[44];
    size_t hdr_have;
} tts_grab_t;

static bool tts_grab_sink(const char *data, size_t len, void *user)
{
    tts_grab_t *g = (tts_grab_t *)user;
    if (s_cancel || s_barge) {
        return false;
    }
    if (g->hdr_have < sizeof(g->hdr)) {
        size_t take = sizeof(g->hdr) - g->hdr_have;
        if (take > len) {
            take = len;
        }
        memcpy(g->hdr + g->hdr_have, data, take);
        g->hdr_have += take;
        data += take;
        len -= take;
        if (g->hdr_have < sizeof(g->hdr)) {
            return true;
        }
        uint32_t rate = 0;
        memcpy(&rate, g->hdr + 24, 4);
        if (rate < 8000 || rate > 48000) {
            rate = 24000;
        }
        g->rate = rate;
    }
    if (g->rate == 0 || len == 0) {
        return true;
    }
    if (g->len + len > AI_TTS_MAX_AUDIO) {
        g->bad = true;
        return false;
    }
    if (g->len + len > g->cap) {
        size_t ncap = (g->cap > 0) ? g->cap : 65536;
        while (ncap < g->len + len) {
            ncap *= 2;
        }
        if (ncap > AI_TTS_MAX_AUDIO) {
            ncap = AI_TTS_MAX_AUDIO;
        }
        char *nb = (char *)heap_caps_realloc(g->buf, ncap, MALLOC_CAP_SPIRAM);
        if (nb == NULL) {
            g->bad = true;
            return false;
        }
        g->buf = nb;
        g->cap = ncap;
    }
    memcpy(g->buf + g->len, data, len);
    g->len += len;
    return true;
}

/* 下载一段文本的 TTS WAV 到新的 PSRAM 缓冲区（调用方负责 heap_caps_free）。
 * 带 25s 收发超时：TTS 服务偶发卡住时不能把合成任务无限挂起。 */
static bool tts_fetch(const char *text, char **out_buf, size_t *out_len, uint32_t *out_rate,
                      int *status_out)
{
    *status_out = 0;
    *out_buf = NULL;
    *out_len = 0;
    *out_rate = 0;
    conn_t c = { 0 };
    const int64_t _t0 = esp_timer_get_time();
    if (!conn_open(&c)) {
        return false;
    }
    const int64_t _t1 = esp_timer_get_time();
    /* 注意：不要给这个 TLS 连接设 SO_RCVTIMEO/SO_SNDTIMEO。实测设了之后
     * mbedtls 的 recv 会返回 MBEDTLS_ERR_NET_RECV_FAILED(-76)，分块响应读一点点就断，
     * 表现为 TTS 音频被截短/缺句。esp-tls 自己有握手超时，读取交给 stream_read_wait 的
     * 15s 等待循环即可。 */
    EXT_RAM_BSS_ATTR static char esc[4096];
    EXT_RAM_BSS_ATTR static char body[6144];
    json_escape(esc, sizeof(esc), text);
    const int n = snprintf(body, sizeof(body),
                           "{\"text\":\"%s\",\"voice_id\":\"%s\",\"format\":\"wav\"}",
                           esc, s_voice);
    if (n <= 0 || n >= (int)sizeof(body)) {
        conn_close(&c);
        return false;
    }
    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "POST /v1/tools/tts HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
             "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
             "Content-Length: %d\r\n\r\n", AI_HOST, s_key, n);
    bool ok = conn_write_str(&c, hdr) && conn_write_all(&c, body, (size_t)n);
    const int64_t _t2 = esp_timer_get_time();

    EXT_RAM_BSS_ATTR static char buf[4096];
    int status = 0;
    bool chunked = false;
    int have = 0;
    int64_t _t3 = 0;
    if (ok) {
        have = conn_read_headers(&c, buf, sizeof(buf), &status, &chunked);
        _t3 = esp_timer_get_time();
        ok = (have >= 0 && status == 200);
        *status_out = status;
        if (!ok && have > 0) {
            int n2 = have < (int)sizeof(s_tts_err) - 1 ? have : (int)sizeof(s_tts_err) - 1;
            memcpy(s_tts_err, buf, (size_t)n2);
            s_tts_err[n2] = 0;
            for (int i = 0; i < n2; i++) {
                if (s_tts_err[i] == 13 || s_tts_err[i] == 10 || s_tts_err[i] == '"' ||
                    s_tts_err[i] == '\\') {
                    s_tts_err[i] = ' ';
                }
            }
        }
    }
    tts_grab_t g = { 0 };
    bool complete = false;
    if (ok) {
        read_chunked(&c, have, buf, sizeof(buf), chunked, tts_grab_sink, &g, &complete);
        if (!complete) {
            ESP_LOGW(TAG, "tts body incomplete: %u bytes received", (unsigned)g.len);
        }
    }
    conn_close(&c);
    const int64_t _t4 = esp_timer_get_time();
    ESP_LOGI(TAG, "tts net: status=%d chunked=%d tls=%d send=%d hdr=%d body=%d ms len=%u",
             status, (int)chunked, (int)((_t1 - _t0) / 1000), (int)((_t2 - _t1) / 1000),
             _t3 ? (int)((_t3 - _t2) / 1000) : -1,
             _t4 ? (int)((_t4 - (_t3 ? _t3 : _t2)) / 1000) : -1, (unsigned)g.len);
    if (!ok || !complete || g.bad || g.len == 0 || g.buf == NULL) {
        if (g.buf != NULL) {
            heap_caps_free(g.buf);
        }
        return false;
    }
    *out_buf = g.buf;
    *out_len = g.len;
    *out_rate = g.rate;
    return true;
}

/* ------------------------------------------------------------------ chat */
typedef struct {
    uint32_t last_push_us;
} chat_ctx_t;


/* ------------------------------------------------ streaming speech queue
 * The answer used to be spoken only after the whole reply had streamed in, which is why the
 * first sound came seconds late and why nothing was said while a tool was being called. Text is
 * now cut into sentences as it arrives and a separate task speaks them in order, so speech
 * starts with the first sentence and keeps up with the text.
 */
#define AI_SPK_SLOTS 6
#define AI_SPK_CAP   16384

EXT_RAM_BSS_ATTR static char s_spk_q[AI_SPK_SLOTS][AI_SPK_CAP];
static volatile int s_spk_head;
static volatile int s_spk_tail;
static SemaphoreHandle_t s_spk_lock;
static SemaphoreHandle_t s_spk_sem;

/* ------------------------------------------------ 流式朗读流水线（边收边播）
 * 每段都是一次 HTTP TTS 请求，format=pcm：响应体就是 24 kHz、16-bit、单声道 PCM。
 *   tts_synth_task：从文本队列取一段 → 建连接/等响应头（约 1 s）→ 边读 PCM 边写环形缓冲；
 *   tts_play_task ：从环形缓冲取 PCM → 写入音频输出管理器（24k 重采样到 16k）实时播放。
 * 合成任务在播放的同时把下一段塞进环形缓冲，长文本也不再等整段下载、段间不断声。
 */
typedef struct {
    int epoch;
    size_t pcm_bytes;
    bool aborted;
    bool complete;
    bool has_odd;
    unsigned char odd;
    int status;
} tts_stream_t;

static StreamBufferHandle_t s_pcm_ring;
static StaticStreamBuffer_t s_pcm_ring_storage;
static uint8_t *s_pcm_ring_mem;
static volatile bool s_tts_playing;
static volatile int s_tts_inflight;
static volatile int s_tts_epoch;
static TaskHandle_t s_tts_synth_task;
static TaskHandle_t s_tts_play_task;
EXT_RAM_BSS_ATTR static char s_tts_text[AI_SPK_CAP];

static void tts_inflight_add(int delta)
{
    if (s_spk_lock != NULL && xSemaphoreTake(s_spk_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_tts_inflight += delta;
        xSemaphoreGive(s_spk_lock);
    } else {
        s_tts_inflight += delta;
    }
}

/* 从文本队列取一段；同时记下 epoch 并先增加 inflight（保证 ai_speak_wait 不漏判）。 */
static bool tts_text_pop(char *out, size_t cap, int *epoch_out)
{
    if (s_spk_lock == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_spk_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return false;
    }
    if (s_spk_tail == s_spk_head) {
        xSemaphoreGive(s_spk_lock);
        return false;
    }
    snprintf(out, cap, "%s", s_spk_q[s_spk_tail]);
    s_tts_inflight++;
    if (epoch_out != NULL) {
        *epoch_out = s_tts_epoch;
    }
    s_spk_tail = (s_spk_tail + 1) % AI_SPK_SLOTS;
    xSemaphoreGive(s_spk_lock);
    return true;
}

/* 把 PCM 写进环形缓冲：满时等待播放任务取走，同时可被取消/打断/清空。 */
static bool tts_ring_write(const char *data, size_t len, int epoch)
{
    size_t off = 0;
    while (off < len) {
        if (s_cancel || s_barge || epoch != s_tts_epoch) {
            return false;
        }
        const size_t sent = xStreamBufferSend(s_pcm_ring, data + off, len - off, pdMS_TO_TICKS(100));
        off += sent;
    }
    return true;
}

/* read_chunked 的 sink：format=pcm 的响应体就是裸 PCM，直接送进环形缓冲。
 * 服务端分块可能落在奇数边界，这里缓存 1 个字节保证 16-bit 采样对齐。 */
static bool tts_stream_sink(const char *data, size_t len, void *user)
{
    tts_stream_t *g = (tts_stream_t *)user;
    if (s_cancel || s_barge || g->epoch != s_tts_epoch) {
        g->aborted = true;
        return false;
    }
    if (len == 0) {
        return true;
    }
    if (g->has_odd) {
        const unsigned char two[2] = { g->odd, (unsigned char)data[0] };
        if (!tts_ring_write((const char *)two, 2, g->epoch)) {
            g->aborted = true;
            return false;
        }
        g->pcm_bytes += 2;
        data++;
        len--;
        g->has_odd = false;
    }
    if ((len & 1) != 0) {
        g->odd = (unsigned char)data[len - 1];
        g->has_odd = true;
        len--;
    }
    if (len > 0) {
        if (!tts_ring_write(data, len, g->epoch)) {
            g->aborted = true;
            return false;
        }
        g->pcm_bytes += len;
    }
    return true;
}

/* 请求一段文本的流式 PCM：只等响应头（约 1 秒），随后边收边写环形缓冲。 */
static int tts_stream_chunk(const char *text, int epoch, tts_stream_t *out)
{
    memset(out, 0, sizeof(*out));
    out->epoch = epoch;
    conn_t c = { 0 };
    const int64_t t0 = esp_timer_get_time();
    if (!conn_open(&c)) {
        return -1;
    }
    EXT_RAM_BSS_ATTR static char esc[32768];
    EXT_RAM_BSS_ATTR static char body[36864];
    json_escape(esc, sizeof(esc), text);
    const int n = snprintf(body, sizeof(body),
                           "{\"text\":\"%s\",\"voice_id\":\"%s\",\"format\":\"pcm\"}",
                           esc, s_voice);
    if (n <= 0 || n >= (int)sizeof(body)) {
        conn_close(&c);
        return -2;
    }
    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "POST /v1/tools/tts HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
             "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
             "Content-Length: %d\r\n\r\n", AI_HOST, s_key, n);
    bool ok = conn_write_str(&c, hdr) && conn_write_all(&c, body, (size_t)n);
    EXT_RAM_BSS_ATTR static char buf[4096];
    int status = 0;
    bool chunked = false;
    int have = 0;
    const int64_t t1 = esp_timer_get_time();
    if (ok) {
        have = conn_read_headers(&c, buf, sizeof(buf), &status, &chunked);
        ok = (have >= 0 && status == 200);
        out->status = status;
        if (!ok && have > 0) {
            int n2 = have < (int)sizeof(s_tts_err) - 1 ? have : (int)sizeof(s_tts_err) - 1;
            memcpy(s_tts_err, buf, (size_t)n2);
            s_tts_err[n2] = 0;
            for (int i = 0; i < n2; i++) {
                if (s_tts_err[i] == 13 || s_tts_err[i] == 10 || s_tts_err[i] == '"' ||
                    s_tts_err[i] == '\\') {
                    s_tts_err[i] = ' ';
                }
            }
        }
    }
    const int64_t t2 = esp_timer_get_time();
    if (ok) {
        read_chunked(&c, have, buf, sizeof(buf), chunked, tts_stream_sink, out, &out->complete);
    }
    conn_close(&c);
    const int64_t t3 = esp_timer_get_time();
    ESP_LOGI(TAG, "tts stream: status=%d chunked=%d hdr=%d ms read=%d ms pcm=%u bytes complete=%d",
             status, (int)chunked, (int)((t1 - t0) / 1000), (int)((t3 - t2) / 1000),
             (unsigned)out->pcm_bytes, (int)out->complete);
    if (!ok) {
        return -3;
    }
    return out->pcm_bytes > 0 ? 0 : -4;
}

static void tts_synth_task(void *arg)
{
    (void)arg;
    for (;;) {
        int epoch = 0;
        while (!tts_text_pop(s_tts_text, sizeof(s_tts_text), &epoch)) {
            xSemaphoreTake(s_spk_sem, pdMS_TO_TICKS(50));
        }
        if (epoch != s_tts_epoch || s_barge || s_cancel) {
            tts_inflight_add(-1);
            continue;
        }
        bool ok = false;
        tts_stream_t st;
        memset(&st, 0, sizeof(st));
        /* 每段最多 50 字（约 10 秒音频）。按 API 约定：响应提前结束算失败，
         * 已播出的无法收回，所以重试整段（最多 3 次，宁可重复几个字也不缺段）。 */
        for (int attempt = 0; attempt < 3; attempt++) {
            if (epoch != s_tts_epoch || s_barge || s_cancel) {
                break;
            }
            const int rc = tts_stream_chunk(s_tts_text, epoch, &st);
            if (st.complete && st.pcm_bytes > 0) {
                ok = true;
                break;
            }
            if (st.aborted || epoch != s_tts_epoch || s_barge || s_cancel) {
                break;
            }
            const bool transient = (st.status == 0 || st.status == 200 || st.status == 429 ||
                                    st.status >= 500);
            if (st.pcm_bytes > 0) {
                ESP_LOGW(TAG, "tts stream ended early: %u bytes pcm (attempt %d/3, status=%d) — retry whole chunk",
                         (unsigned)st.pcm_bytes, attempt + 1, st.status);
                if (attempt < 2) {
                    vTaskDelay(pdMS_TO_TICKS(300));
                    continue;
                }
                ok = true;      /* 最后一次仍中途断开：至少已经播出一部分，接受并继续下一段 */
                break;
            }
            if (transient && attempt < 2) {
                ESP_LOGW(TAG, "tts stream retry (attempt %d/3, rc=%d status=%d)",
                         attempt + 1, rc, st.status);
                vTaskDelay(pdMS_TO_TICKS(attempt == 0 ? 400 : 900));
                continue;
            }
            break;
        }
        if (!ok && !s_cancel && !s_barge && epoch == s_tts_epoch) {
            s_diag_err = 5;
            s_diag_tls = 1000 + st.status;
            ESP_LOGW(TAG, "tts synth fail: status=%d tls=%d err=%.80s text=%.40s",
                     st.status, s_diag_tls, s_tts_err, s_tts_text);
        }
        tts_inflight_add(-1);
    }
}

static void tts_play_task(void *arg)
{
    (void)arg;
    EXT_RAM_BSS_ATTR static int16_t block[4096];   /* 0.17 s @ 24 kHz 一块 */
    int stream_h = -1;
    int play_epoch = 0;
    int64_t t0 = 0;
    size_t bytes_total = 0;
    for (;;) {
        const int epoch = s_tts_epoch;
        if (play_epoch != epoch) {
            if (stream_h >= 0) {
                tg_audio_speech_drain(stream_h);
            }
            stream_h = -1;
            while (xStreamBufferBytesAvailable(s_pcm_ring) > 0) {
                xStreamBufferReceive(s_pcm_ring, block, sizeof(block), 0);
            }
            if (s_tts_playing) {
                ESP_LOGI(TAG, "tts play cleared (epoch %d -> %d)", play_epoch, epoch);
            }
            s_tts_playing = false;
            play_epoch = epoch;
            bytes_total = 0;
            t0 = 0;
            continue;
        }
        if (s_barge || s_cancel) {
            if (stream_h >= 0) {
                tg_audio_speech_drain(stream_h);
                stream_h = -1;
            }
            while (xStreamBufferBytesAvailable(s_pcm_ring) > 0) {
                xStreamBufferReceive(s_pcm_ring, block, sizeof(block), 0);
            }
            if (s_tts_playing) {
                ESP_LOGI(TAG, "tts play stopped by %s", s_cancel ? "cancel" : "barge-in");
            }
            s_tts_playing = false;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        const size_t got = xStreamBufferReceive(s_pcm_ring, block, sizeof(block), pdMS_TO_TICKS(40));
        if (got >= 2) {
            if (!s_tts_playing) {
                if (!tg_audio_init(16000)) {
                    s_diag_err = 5;
                    ESP_LOGW(TAG, "tts play: audio init failed");
                } else {
                    stream_h = tg_audio_speech_open(24000);
                    if (stream_h >= 0) {
                        t0 = esp_timer_get_time();
                        bytes_total = 0;
                        s_tts_playing = true;
                        ESP_LOGI(TAG, "tts play start: stream 24000 Hz -> %d Hz", tg_audio_rate());
                    } else {
                        ESP_LOGW(TAG, "tts play: stream open failed");
                    }
                }
            }
            if (stream_h >= 0) {
                const int samples = (int)(got / 2);
                const int w = tg_audio_speech_write(stream_h, block, samples);
                if (w > 0) {
                    bytes_total += (size_t)w * 2;
                }
            }
            continue;
        }
        /* 缓冲空了：队列空、合成空闲、也没有在播，说明这一轮说完了 */
        if (s_tts_playing && s_tts_inflight == 0 && s_spk_head == s_spk_tail &&
            xStreamBufferBytesAvailable(s_pcm_ring) == 0) {
            if (stream_h >= 0) {
                tg_audio_speech_drain(stream_h);
            }
            s_diag_tts_ms = (int)((esp_timer_get_time() - t0) / 1000);
            s_diag_tts_bytes = (int)bytes_total;
            s_diag_tts_rate = 24000;
            s_diag_codec_rate = tg_audio_rate();
            ESP_LOGI(TAG, "tts play done: %u bytes @ 24000 Hz in %d ms",
                     (unsigned)bytes_total, s_diag_tts_ms);
            s_tts_playing = false;
            stream_h = -1;
        }
    }
}

/* 助手要录音：向设备管理器申报「我需要麦克风，16 kHz」。成功就会把通路切回这个速率并确保采集
 * 通道开着 —— 应用（例如播放器）把速率改掉之后，这是唯一负责还原的地方。 */
static bool s_mic_held;

static bool ai_claim_mic(void)
{
    static const int rate = 16000;
    if (s_mic_held) {
        return true;
    }
    /* Priority 2: the assistant always gets the microphone. If a background recording holds it, this
     * preempts it; the recorder notices through tg_dev_held_by() and pauses until the turn ends. */
    if (tg_dev_acquire_prio("mic", "assistant", &rate, TG_DEV_PRIO_ASSISTANT) != 0) {
        ESP_LOGW(TAG, "microphone held by someone else, not recording");
        return false;
    }
    s_mic_held = true;
    return true;
}

static void ai_release_mic(void)
{
    if (s_mic_held) {
        s_mic_held = false;
        tg_dev_release("mic", "assistant");
    }
}

static void ai_speak_init(void)
{
    if (s_spk_lock == NULL) {
        s_spk_lock = xSemaphoreCreateMutex();
    }
    if (s_spk_sem == NULL) {
        s_spk_sem = xSemaphoreCreateBinary();
    }
    if (s_pcm_ring == NULL && s_spk_lock != NULL) {
        s_pcm_ring_mem = (uint8_t *)heap_caps_malloc(AI_PCM_RING_BYTES, MALLOC_CAP_SPIRAM);
        if (s_pcm_ring_mem != NULL) {
            s_pcm_ring = xStreamBufferCreateStatic(AI_PCM_RING_BYTES, 1,
                                                   s_pcm_ring_mem, &s_pcm_ring_storage);
        }
        if (s_pcm_ring == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the PCM ring (%u bytes)", (unsigned)AI_PCM_RING_BYTES);
            return;
        }
    }
    if (s_tts_synth_task == NULL && s_pcm_ring != NULL && s_spk_lock != NULL) {
        xTaskCreate(tts_synth_task, "tg_tts_syn", 12288, NULL, 4, &s_tts_synth_task);
    }
    if (s_tts_play_task == NULL && s_pcm_ring != NULL) {
        xTaskCreate(tts_play_task, "tg_tts_play", 4096, NULL, 4, &s_tts_play_task);
    }
}

static void ai_say_reset_pending(void);

/* Drop everything that is still waiting to be spoken (a barge-in, or the page being left). */
static void ai_speak_clear(void)
{
    if (s_spk_lock != NULL && xSemaphoreTake(s_spk_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_tts_epoch++;              /* 正在合成/已合成待播的句子全部标记作废 */
        s_spk_tail = s_spk_head;
        xSemaphoreGive(s_spk_lock);
    } else {
        s_tts_epoch++;
    }
    ai_say_reset_pending();
}

/* Wait until the queue is empty and nothing is playing. */
static void ai_speak_wait(void)
{
    for (int i = 0; i < 12000; i++) {                   /* up to about 20 min (long text) */
        const bool empty = (s_spk_head == s_spk_tail) && (s_tts_inflight == 0) &&
                           !s_tts_playing &&
                           (s_pcm_ring == NULL || xStreamBufferBytesAvailable(s_pcm_ring) == 0);
        if (empty) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void ai_speak_push(const char *text)
{
    if (text == NULL || text[0] == 0 || s_spk_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_spk_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return;
    }
    const int next = (s_spk_head + 1) % AI_SPK_SLOTS;
    if (next == s_spk_tail) {
        xSemaphoreGive(s_spk_lock);
        ESP_LOGW(TAG, "speech queue full, dropping a sentence");
        return;
    }
    snprintf(s_spk_q[s_spk_head], AI_SPK_CAP, "%s", text);
    s_spk_head = next;
    xSemaphoreGive(s_spk_lock);
    xSemaphoreGive(s_spk_sem);
}

/* ---- 按字数累积切段（替代“每句一发”）----
 * 第一段攒到 AI_TTS_FIRST_CHARS（50 字，用户要求）就切，保证尽早开口；
 * 之后每段最多 AI_TTS_CHUNK_CHARS（8192 字，用户要求）；流式播放不再受音频内存限制。
 * 切点优先落在句末标点，避免半句。 */
EXT_RAM_BSS_ATTR static char s_say_pend[AI_SPK_CAP];
static int s_say_pend_len;
static int s_say_chars;
static int s_say_cost;
static int s_say_last_end;        /* 最近一个句末标点之后的字节偏移（0 = 无） */
static bool s_say_first_done;     /* 本轮回答是否已经切过第一段 */

static int utf8_char_cost(int clen)
{
    switch (clen) {
    case 4: return 12000;   /* emoji 等 */
    case 3: return 11000;   /* 汉字：实测约 10 KB/字（24 kHz WAV），留余量 */
    case 2: return 7000;
    default: return 5000;   /* ASCII */
    }
}

/* 判断 s_say_pend[0..len) 是否以句末标点结尾；返回标点起始偏移，否则 -1 */
static int tts_sentence_end_at(const char *p, int len)
{
    if (len <= 0) {
        return -1;
    }
    const char c = p[len - 1];
    if (c == '\n' || c == '.' || c == '!' || c == '?' || c == ';') {
        return len - 1;
    }
    if (len >= 3) {
        const unsigned char *u = (const unsigned char *)(p + len - 3);
        if (u[0] == 0xE3 && u[1] == 0x80 && u[2] == 0x82) {          /* 。 */
            return len - 3;
        }
        if (u[0] == 0xEF && u[1] == 0xBC &&
            (u[2] == 0x81 || u[2] == 0x9F || u[2] == 0x9B)) {        /* ！？； */
            return len - 3;
        }
    }
    return -1;
}

static void tts_recount_pending(void)
{
    s_say_pend_len = (int)strlen(s_say_pend);
    s_say_chars = 0;
    s_say_cost = 0;
    s_say_last_end = 0;
    for (int i = 0; i < s_say_pend_len; ) {
        const unsigned char c = (unsigned char)s_say_pend[i];
        int clen = 1;
        if ((c & 0xE0) == 0xC0) {
            clen = 2;
        } else if ((c & 0xF0) == 0xE0) {
            clen = 3;
        } else if ((c & 0xF8) == 0xF0) {
            clen = 4;
        }
        if (i + clen > s_say_pend_len) {
            break;
        }
        s_say_chars++;
        s_say_cost += utf8_char_cost(clen);
        if (tts_sentence_end_at(s_say_pend, i + clen) >= 0) {
            s_say_last_end = i + clen;
        }
        i += clen;
    }
}

static void ai_say_reset_pending(void)
{
    s_say_pend[0] = 0;
    s_say_pend_len = 0;
    s_say_chars = 0;
    s_say_cost = 0;
    s_say_last_end = 0;
    s_say_first_done = false;
}

/* 把累积文本切一段入队。min_cut：优先选不小于该偏移的最后一个句末标点，否则整段切。 */
static void tts_push_pending_chunk(int min_cut)
{
    if (s_say_pend_len <= 0) {
        s_say_pend[0] = 0;
        return;
    }
    int cut = s_say_pend_len;
    if (s_say_last_end > 0 && s_say_last_end < s_say_pend_len && s_say_last_end >= min_cut) {
        cut = s_say_last_end;
    }
    if (cut > AI_SPK_CAP - 1) {
        cut = AI_SPK_CAP - 1;
    }
    EXT_RAM_BSS_ATTR static char tmp[AI_SPK_CAP];
    memcpy(tmp, s_say_pend, (size_t)cut);
    tmp[cut] = 0;
    ai_speak_push(tmp);
    const int rest = s_say_pend_len - cut;
    if (rest > 0) {
        memmove(s_say_pend, s_say_pend + cut, (size_t)rest);
    }
    s_say_pend[rest] = 0;
    tts_recount_pending();
    s_say_first_done = true;
    ESP_LOGI(TAG, "tts chunk: %d bytes queued, rest %d bytes (chars=%d cost=%d)",
             cut, rest, s_say_chars, s_say_cost);
}

static void ai_say_feed(const char *delta, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        const unsigned char ch = (unsigned char)delta[i];
        if (s_say_pend_len + 4 >= (int)sizeof(s_say_pend)) {
            tts_push_pending_chunk(1);
            if (s_say_pend_len + 4 >= (int)sizeof(s_say_pend)) {
                continue;
            }
        }
        s_say_pend[s_say_pend_len++] = (char)ch;
        s_say_pend[s_say_pend_len] = 0;
        /* 从末尾回看，判断是否刚好凑齐一个完整 UTF-8 字符 */
        int pos = s_say_pend_len - 1;
        int cont = 0;
        while (pos >= 0 && cont < 3 && ((unsigned char)s_say_pend[pos] & 0xC0) == 0x80) {
            pos--;
            cont++;
        }
        if (pos < 0) {
            continue;
        }
        const unsigned char lead = (unsigned char)s_say_pend[pos];
        int need = 1;
        if ((lead & 0xE0) == 0xC0) {
            need = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            need = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            need = 4;
        }
        if (cont + 1 < need) {
            continue;               /* 半个字符：等后续字节 */
        }
        s_say_chars++;
        s_say_cost += utf8_char_cost(need);
        if (tts_sentence_end_at(s_say_pend, s_say_pend_len) >= 0) {
            s_say_last_end = s_say_pend_len;
        }
        const int char_limit = s_say_first_done ? AI_TTS_CHUNK_CHARS : AI_TTS_FIRST_CHARS;
        if (s_say_chars >= char_limit) {
            const int min_cut = s_say_first_done ? (s_say_pend_len / 2) : (AI_TTS_FIRST_CHARS / 2);
            tts_push_pending_chunk(min_cut);
        }
    }
}

static void ai_say_flush(void)
{
    if (s_say_pend_len > 0) {
        s_say_last_end = 0;        /* 收尾：整段全部推出去 */
        tts_push_pending_chunk(1);
    }
    s_say_first_done = false;      /* 下一轮回答重新从小段开始 */
}

static void chat_delta(const char *delta, size_t len, void *user)
{
    chat_ctx_t *cc = (chat_ctx_t *)user;
    reply_append(delta, len);
    ai_say_feed(delta, len);
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (now - cc->last_push_us > 120) {      /* refresh the panel while text streams */
        cc->last_push_us = now;
        tg_shell_ai_update(TG_AI_SPEAK, s_reply);
    }
}

/* The prompt forbids markdown, and the model still occasionally decorates an answer with
 * asterisks or hash marks. They are removed here as well: the text is read aloud, and a
 * stray "**" is spoken as a pause in the middle of a word. */
static void md_clean(char *s)
{
    char *out = s;
    bool line_start = true;
    for (char *in = s; *in != 0; in++) {
        const char c = *in;
        if (c == '*' || c == '#' || c == '`' || c == '_' || c == '~' || c == '|') {
            continue;                       /* decoration only, never content */
        }
        if (line_start) {
            if (c == ' ' || c == '\t') {
                continue;
            }
            if (c == '>' || c == '-') {
                continue;                   /* a quote mark or a bullet */
            }
            if (c >= '1' && c <= '9' && in[1] == '.' && in[2] == ' ') {
                in += 2;                    /* "1. " numbering */
                continue;
            }
            line_start = false;
        }
        if (c == '\n') {
            line_start = true;
        }
        *out++ = c;
    }
    *out = 0;
}

static void set_state(tg_ai_state_t st);
static bool chat_photo_round(const char *ask);

static size_t append_system_prompt(size_t n);

/* Append one turn. The screen is small and the answer is read aloud, so the text has to stay
 * short and free of decoration; the model is told that once, plainly, rather than being
 * reminded about the hardware over and over. */
static size_t append_system_prompt(size_t n)
{
    char prompt[2400];
    char esc[3600];
    snprintf(prompt, sizeof(prompt),
             "你是 TGAI，名字来自模型「%s」。你在一副智能眼镜里运行，用户戴在头上，"
             "用语音和你说话，你的回答会被朗读出来，同时显示在一块很小的屏幕上。\n"
             "回答方式：中文口语，简洁，先给结论，再补必要的细节；一般不超过 50 个字（约两句话），"
             "只有用户明确要求详细介绍或长内容时才展开；"
             "屏幕小，所以能省的字都省掉，但关键信息（数字、名字、结论）必须保留。\n"
             "不要向用户描述你的硬件、屏幕尺寸、你运行在哪里，也不要解释你的限制；"
             "自己知道是一副眼镜就够了。\n"
             "不要使用任何 Markdown 符号：不要星号、井号、反引号、下划线、大于号、"
             "竖线、列表符号、表格、代码块和表情；需要分点时用逗号把话连成句子。\n"
             "调用工具时前后最多说一句很短的话，比如「我看一下」，不要逐步解说过程，"
             "把话留到最后回答；工具跑完直接给结论。\n"
             "用户说打开、启动、进入某个应用时，你必须真的调用 open_app 这个工具，"
             "不能只在嘴上答应：只回一句「好的，正在打开」而不调用工具，用户那边什么都不会发生。\n"
             "遇到实时信息（新闻、天气、股价、比赛、日期）先联网核实再回答；"
             "看不清或不确定就直说不知道，不要编造。",
             s_model);
    json_escape(esc, sizeof(esc), prompt);
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"role\":\"system\",\"content\":\"%s\"},", esc);
    return n;
}

static size_t append_user_message(size_t n, const char *esc_ask, bool with_photo);

/* Append the closing user message. Normally that is just the question as text; when the wearer
 * armed the camera (forward gesture on the assistant page) the same message also carries a
 * photograph, so the model answers with the picture in front of it and no tool round is needed.
 * Returns the new body length, or 0 when nothing could be appended. */
static size_t append_user_message(size_t n, const char *esc_ask, bool with_photo)
{
    if (!with_photo) {
        n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                              "{\"role\":\"user\",\"content\":\"%s\"}]}", esc_ask);
        return n;
    }
    /* tool_note_armed: the same visible note for the aimed-photo path. */
    reply_append("\n工具：take_photo 带上照片", 33);
    set_state(TG_AI_WORK);
    uint8_t *jpg = NULL;
    int jw = 0, jh = 0;
    /* Full resolution: the sensor is 800x800 and the wearer asked for no downscaling. */
    const int jlen = tg_vision_jpeg(800, 90, &jpg, &jw, &jh);
    char *b64 = NULL;
    const int blen = (jlen > 0 && jpg != NULL) ? tg_vision_base64(jpg, jlen, &b64) : -1;
    if (jpg != NULL) {
        heap_caps_free(jpg);
    }
    if (blen <= 0 || b64 == NULL) {
        ESP_LOGW(TAG, "armed photo could not be taken, sending text only");
        reply_append("\n[拍照工具调用失败]", 27);
        ctx_add_event("[拍照工具调用失败]");
        n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                              "{\"role\":\"user\",\"content\":\"%s\"}]}", esc_ask);
        return n;
    }
    if (n + (size_t)blen + 1024 >= AI_JSON_CAP) {
        heap_caps_free(b64);
        ESP_LOGE(TAG, "photo would overflow the request (%d bytes)", blen);
        return 0;
    }
    ESP_LOGI(TAG, "sending an armed photo: %d bytes jpeg -> %d base64", jlen, blen);
    reply_append("\n[拍照工具调用成功]", 27);
    ctx_add_event("[拍照工具调用成功]");
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"%s\"},"
                          "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,",
                          esc_ask);
    memcpy(s_json + n, b64, (size_t)blen);
    n += (size_t)blen;
    heap_caps_free(b64);
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n, "\"}}]}]}");
    return n;
}

static bool do_chat(const char *ask, char *reply, size_t reply_cap)
{
    const int64_t s_chat_t0 = esp_timer_get_time();
    (void)reply;
    (void)reply_cap;
    if (s_json == NULL) {
        return false;
    }
    /* history first, then the new question */
    size_t n = 0;
    /* deepseek-flash is the model the web search tools are served on. The model decides
     * whether a question needs the web; nothing is executed on this device. */
    /* deepseek_web_search is served by deepseek-flash only. Sending that tool to any other model is answered with
     * HTTP 400 for the whole request, which looked like "the glasses never received the key". */
    const bool web_tool = strcmp(s_model, "deepseek-flash") == 0;
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"model\":\"%s\",\"stream\":true,\"tools\":[", s_model);
    if (web_tool) {
        n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                              "{\"type\":\"deepseek_web_search\",\"name\":\"deepseek_web_search\"},");
    }
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"type\":\"function\",\"function\":{"
                          "\"name\":\"take_photo\","
                          "\"description\":\"Look at the scene through the glasses camera."
                          " Call it when the answer depends on what the wearer can see and"
                          " that view is not already in this conversation: what is this,"
                          " what does it say, what am I looking at. If a photo or its"
                          " description is already here, answer from that instead - do not"
                          " take another one. Say at most one short sentence around the call.\","
                                                     "\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
                           "{\"type\":\"function\",\"function\":{"
                           "\"name\":\"set_volume\","
                           "\"description\":\"Change the speaker volume of the glasses."
                           " Use it only when the wearer asks for louder or quieter sound,"
                           " or names a level. The range is 0 to 100.\","
                           "\"parameters\":{\"type\":\"object\",\"properties\":{"
                           "\"level\":{\"type\":\"integer\","
                           "\"description\":\"new volume, 0 to 100\"}},\"required\":[\"level\"]}}},"
                           "{\"type\":\"function\",\"function\":{"
                           "\"name\":\"open_app\","
                           "\"description\":\"Open an application on the glasses. Use it when the wearer"
                           " asks to open, start or switch to an app, for example 打开坏苹果 or 打开相机."
                           " Pass the name the wearer used; if it is not installed the call fails and you"
                           " should say so plainly.\","
                           "\"parameters\":{\"type\":\"object\",\"properties\":{"
                           "\"name\":{\"type\":\"string\","
                           "\"description\":\"application name as the wearer said it\"}},"
                           "\"required\":[\"name\"]}}}," AI_TOOL_IOT ","
                           "{\"type\":\"function\",\"function\":{"
                           "\"name\":\"list_apps\","
                           "\"description\":\"List the applications installed on the glasses."
                           " Call it when the wearer asks which apps are installed or what can be opened.\","
                           "\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
                           "{\"type\":\"function\",\"function\":{"
                           "\"name\":\"delegate_to_pc\","
                           "\"description\":\"Hand a task to the AI on the computer, the same way the phone does."
                           " Use it when the wearer wants something done on the desktop: files, desktop"
                           " applications, or anything the glasses cannot do alone.\","
                           "\"parameters\":{\"type\":\"object\",\"properties\":{"
                           "\"task\":{\"type\":\"string\",\"description\":\"what the computer should do\"}},"
                           "\"required\":[\"task\"]}}},"
                           "{\"type\":\"function\",\"function\":{"
                           "\"name\":\"uninstall_app\","
                           "\"description\":\"Uninstall an application from the glasses by its id. Only use it when the"
                           " wearer clearly asks to remove an application.\","
                           "\"parameters\":{\"type\":\"object\",\"properties\":{"
                           "\"id\":{\"type\":\"string\",\"description\":\"application id, as listed by list_apps\"}},"
                           "\"required\":[\"id\"]}}}],"
                          "\"messages\":[");
    n = append_system_prompt(n);
    if (s_ctx != NULL && s_ctx_len > 0) {
        char *save = NULL;
        char esc[1600];
        /* strtok_r writes NUL bytes into the string it walks. Doing that to s_ctx itself
         * destroyed the stored conversation, so the next turn replayed one mangled line and
         * the service rejected the request - the second question never got an answer. */
        static char view[AI_CTX_CAP + 1];
        /* Only the tail of the conversation is sent. The whole transcript grows without
         * bound, and with the system prompt and JSON escaping the request body used to
         * overflow its buffer, which the service rejects as a malformed request - the
         * second turn then produced no answer at all. */
        const size_t keep = AI_CTX_SEND_CHARS;
        size_t from = 0;
        if (s_ctx_len > keep) {
            from = s_ctx_len - keep;
            const char *nl = strchr(s_ctx + from, '\n');
            if (nl != NULL) {
                from = (size_t)(nl - s_ctx) + 1;
            }
        }
        const size_t copied = s_ctx_len - from;
        memcpy(view, s_ctx + from, copied);
        view[copied] = 0;
        for (char *line = strtok_r(view, "\n", &save); line != NULL;
             line = strtok_r(NULL, "\n", &save)) {
            if (strlen(line) < 3) {
                continue;
            }
            /* A device event (tool result, error) is replayed as a user message, so the
             * model keeps track of what really happened and not only of what was said. */
            const char *role = (line[0] == 'u') ? "user" : "assistant";
            if (line[0] == 's') {
                char ev[256];
                snprintf(ev, sizeof(ev), "（设备事件）%s", line + 2);
                json_escape(esc, sizeof(esc), ev);
            } else {
                json_escape(esc, sizeof(esc), line + 2);
            }
            n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                                  "{\"role\":\"%s\",\"content\":\"%s\"},", role, esc);
        }
    }
    char esc[1600];
    json_escape(esc, sizeof(esc), ask);
    if (n + strlen(esc) + 64 >= AI_JSON_CAP) {
        ESP_LOGE(TAG, "request body would overflow (%u)", (unsigned)n);
        return false;
    }
    /* A photo the wearer asked for rides along with this same message. */
    const bool with_photo = (s_attach_photo != 0);
    s_attach_photo = 0;
    const size_t after_user = append_user_message(n, esc, with_photo);
    if (after_user == 0) {
        return false;
    }
    n = after_user;

    conn_t c = { 0 };
    if (!conn_open(&c)) {
        return false;
    }
    chat_ctx_t cc = { 0 };
    const bool ok = post_sse(&c, "/v1/chat/completions", s_json, n, chat_delta, &cc, NULL);
    conn_close(&c);
    /* The model asked to look: take one photo and let it answer with that picture as
     * the result of its own tool call. One user turn, two model calls. */
    const bool want_volume = (strcmp(s_tool_pending, "set_volume") == 0);
    const bool want_photo = (strcmp(s_tool_pending, "take_photo") == 0);
    if (want_volume) {
        int level = tg_shell_volume();
        const char *lv = strstr(s_tool_args, "\"level\"");
        if (lv != NULL) {
            lv = strchr(lv, ':');
            if (lv != NULL) {
                level = atoi(lv + 1);
            }
        }
        tg_shell_set_volume(level);
        reply_append("\n[音量工具调用成功]", (int)strlen("\n[音量工具调用成功]"));
        ctx_add_event("[音量工具调用成功]");
        ESP_LOGI(TAG, "volume set to %d by the model", level);
    }
    if (strcmp(s_tool_pending, "list_apps") == 0) {
        /* The menu already knows which applications exist, so the tool answers from it instead of letting the model
         * invent names. The result goes into the context so the next round can answer in words. */
        extern const int tg_shell_app_ids(const char **ids, int max);
        const char *ids[24];
        const int total = tg_shell_app_ids(ids, 24);
        char list[192] = { 0 };
        size_t o = 0;
        for (int i = 0; i < total && o + 32 < sizeof(list); i++) {
            o += (size_t)snprintf(list + o, sizeof(list) - o, "%s%s", i ? ", " : "", ids[i]);
        }
        char ev[256];
        snprintf(ev, sizeof(ev), "[应用列表工具调用成功] 已安装 %d 个应用: %s", total, list);
        reply_append("\n[应用列表工具调用成功]", (int)strlen("\n[应用列表工具调用成功]"));
        ctx_add_event(ev);
        ESP_LOGI(TAG, "app list requested by the model: %d apps", total);
    }
    if (strcmp(s_tool_pending, "delegate_to_pc") == 0) {
        /* The wearer asked the computer to do something. This is the same path the phone uses: the link task posts
         * the text to the desktop agent, which tags it as coming from the glasses and answers back. */
        char task[160] = { 0 };
        const char *tk = strstr(s_tool_args, "\"task\"");
        if (tk != NULL) {
            tk = strchr(tk, ':');
            if (tk != NULL) {
                tk = strchr(tk, '"');
                if (tk != NULL) {
                    tk++;
                    size_t o = 0;
                    while (*tk != 0 && *tk != '"' && o + 1 < sizeof(task)) {
                        task[o++] = *tk++;
                    }
                    task[o] = 0;
                }
            }
        }
        if (task[0] != 0) {
            extern void tg_shell_pc_task_set(const char *text);
            extern int tg_shell_pc_ack_seq(void);
            extern int tg_shell_pc_ack_state(void);
            const int before = tg_shell_pc_ack_seq();
            tg_shell_pc_task_set(task);
            /* Wait for the computer to acknowledge receipt. Reporting success the moment the flag was set meant a
             * send that never left looked exactly like one that was accepted, which is what the wearer kept seeing. */
            int acked = -1;
            for (int i = 0; i < 80; i++) {                 /* up to 20 s: the link task may be mid-poll */
                vTaskDelay(pdMS_TO_TICKS(250));
                if (tg_shell_pc_ack_seq() != before) {
                    acked = tg_shell_pc_ack_state();
                    break;
                }
            }
            char ev[256];
            if (acked == 1) {
                snprintf(ev, sizeof(ev), "[电脑任务工具调用成功] 电脑已收到，正在处理: %s", task);
                reply_append("\n[电脑已收到]", (int)strlen("\n[电脑已收到]"));
            } else if (acked == 2) {
                snprintf(ev, sizeof(ev), "[电脑任务工具调用失败] 电脑拒绝了这个任务: %s", task);
                reply_append("\n[电脑没有接受任务]", (int)strlen("\n[电脑没有接受任务]"));
            } else {
                snprintf(ev, sizeof(ev), "[电脑任务工具调用失败] 电脑没有回应: %s", task);
                reply_append("\n[电脑没有回应]", (int)strlen("\n[电脑没有回应]"));
            }
            ctx_add_event(ev);
            ESP_LOGI(TAG, "delegated to pc by the model: acked=%d task=%s", acked, task);
        } else {
            reply_append("\n[电脑任务缺少内容]", (int)strlen("\n[电脑任务缺少内容]"));
            ctx_add_event("[电脑任务工具调用失败] 没有给出任务内容");
        }
    }
    if (strcmp(s_tool_pending, "uninstall_app") == 0) {
        char id[48] = { 0 };
        const char *pi = strstr(s_tool_args, "\"id\"");
        if (pi != NULL) {
            pi = strchr(pi, ':');
            if (pi != NULL) {
                pi = strchr(pi, '"');
                if (pi != NULL) {
                    pi++;
                    size_t o = 0;
                    while (*pi != 0 && *pi != '"' && o + 1 < sizeof(id)) {
                        id[o++] = *pi++;
                    }
                    id[o] = 0;
                }
            }
        }
        extern int tg_portal_uninstall(const char *id);
        const int removed = (id[0] != 0) ? tg_portal_uninstall(id) : -1;
        char ev[160];
        if (removed >= 0) {
            snprintf(ev, sizeof(ev), "[卸载工具调用成功] 已卸载应用 %s（%d 项）", id, removed);
            reply_append("\n[已卸载应用]", (int)strlen("\n[已卸载应用]"));
        } else {
            snprintf(ev, sizeof(ev), "[卸载工具调用失败] 应用 %s 无法卸载", id);
            reply_append("\n[卸载失败]", (int)strlen("\n[卸载失败]"));
        }
        ctx_add_event(ev);
        ESP_LOGI(TAG, "uninstall by the model: %s -> %d", id, removed);
    }
    if (strcmp(s_tool_pending, "iot_query") == 0) {
        /* The table comes from the computer, which is the only place devices are registered. The model is given the
         * names, not just a count, so it can answer the wearer's actual question. */
        extern int tg_shell_iot_count(void);
        extern const char *tg_shell_iot_json(void);
        const int total = tg_shell_iot_count();
        const char *raw = tg_shell_iot_json();
        char names[120] = { 0 };
        int used = 0;
        int found = 0;
        const char *scan = raw;
        while (scan != NULL && *scan != 0 && used < (int)sizeof(names) - 24) {
            const char *k = strstr(scan, "\"name\"");
            if (k == NULL) {
                break;
            }
            const char *q1 = strchr(k, ':');
            if (q1 == NULL) {
                break;
            }
            q1 = strchr(q1, '"');
            if (q1 == NULL) {
                break;
            }
            q1++;
            const char *q2 = strchr(q1, '"');
            if (q2 == NULL) {
                break;
            }
            const int len = (int)(q2 - q1);
            if (found > 0 && used < (int)sizeof(names) - 2) {
                names[used++] = ',';
                names[used++] = ' ';
            }
            for (int i = 0; i < len && used < (int)sizeof(names) - 1; i++) {
                names[used++] = q1[i];
            }
            names[used] = 0;
            found++;
            scan = q2 + 1;
        }
        char note[200];
        if (total <= 0) {
            snprintf(note, sizeof(note), "\n[设备表为空：电脑端尚未注册设备]");
        } else {
            snprintf(note, sizeof(note), "\n[设备表 %d 台：%s]", total, names);
        }
        reply_append(note, (int)strlen(note));
        ctx_add_event(note);
        ESP_LOGI(TAG, "iot_query_tool_handled -> %d device(s): %s", total, names);
    }
    if (strcmp(s_tool_pending, "iot_control") == 0) {
        /* Forward the command to the computer, which owns the device. The glasses have no transport of their own to
         * the controller; the link task carries it and the desktop writes it out. */
        char dev[40] = { 0 };
        char cmd[40] = { 0 };
        const char *pdev = strstr(s_tool_args, "\"device\"");
        if (pdev != NULL) {
            const char *c = strchr(pdev, ':');
            if (c != NULL) {
                c = strchr(c, '"');
                if (c != NULL) {
                    c++;
                    size_t o = 0;
                    while (*c != 0 && *c != '"' && o + 1 < sizeof(dev)) {
                        dev[o++] = *c++;
                    }
                    dev[o] = 0;
                }
            }
        }
        const char *pcmd = strstr(s_tool_args, "\"command\"");
        if (pcmd != NULL) {
            const char *c = strchr(pcmd, ':');
            if (c != NULL) {
                c = strchr(c, '"');
                if (c != NULL) {
                    c++;
                    size_t o = 0;
                    while (*c != 0 && *c != '"' && o + 1 < sizeof(cmd)) {
                        cmd[o++] = *c++;
                    }
                    cmd[o] = 0;
                }
            }
        }
        if (dev[0] != 0 && cmd[0] != 0) {
            extern void tg_shell_iot_cmd_set(const char *device, const char *command);
            tg_shell_iot_cmd_set(dev, cmd);
            char note[140];
            snprintf(note, sizeof(note), "\n[已把指令 %s 发给 %s]", cmd, dev);
            reply_append(note, (int)strlen(note));
            ctx_add_event(note);
            ESP_LOGI(TAG, "iot_control_dispatched %s -> %s", cmd, dev);
        } else {
            ESP_LOGW(TAG, "iot_control missing device or command");
        }
    }
    if (strcmp(s_tool_pending, "pc_delegate") == 0) {
        char task[150] = { 0 };
        const char *pt = strstr(s_tool_args, "\"task\"");
        if (pt != NULL) {
            const char *c = strchr(pt, ':');
            if (c != NULL) {
                c = strchr(c, '"');
                if (c != NULL) {
                    c++;
                    size_t o = 0;
                    while (*c != 0 && *c != '"' && o + 1 < sizeof(task)) {
                        task[o++] = *c++;
                    }
                    task[o] = 0;
                }
            }
        }
        if (task[0] != 0) {
            extern void tg_shell_pc_task_set(const char *text);
            tg_shell_pc_task_set(task);
            char note[180];
            snprintf(note, sizeof(note), "\n[任务已交给电脑：%s]", task);
            reply_append(note, (int)strlen(note));
            ctx_add_event(note);
            ESP_LOGI(TAG, "pc_delegate_dispatched: %s", task);
        } else {
            ESP_LOGW(TAG, "pc_delegate missing task");
        }
    }
    if (strcmp(s_tool_pending, "open_app") == 0) {
        /* The name the wearer used, read out of the model's arguments. tg_shell_open_app_by_name()
         * resolves it against the menu labels and the applications on the card, so Chinese names and
         * ids both work and an unknown one fails cleanly instead of opening the wrong thing. */
        char want[40] = { 0 };
        const char *nm = strstr(s_tool_args, "\"name\"");
        if (nm != NULL) {
            nm = strchr(nm, ':');
            if (nm != NULL) {
                nm = strchr(nm, '"');
                if (nm != NULL) {
                    nm++;
                    size_t o = 0;
                    while (*nm != 0 && *nm != '"' && o + 1 < sizeof(want)) {
                        want[o++] = *nm++;
                    }
                    want[o] = 0;
                }
            }
        }
        extern bool tg_shell_app_id_by_name(const char *name, char *out, size_t cap);
        if (want[0] != 0 && tg_shell_app_id_by_name(want, s_open_when_done,
                                                    sizeof(s_open_when_done))) {
            /* This turn is finished: the answer has been spoken and the application is about to take
             * the screen, so there is nothing left to listen for. Without this flag the loop went
             * straight into another listening round, and the wearer saw "聆听中" before the app
             * appeared - and the microphone heard the assistant's own sentence being spoken. */
            s_opened_app = true;
            reply_append("\n[打开应用工具调用成功]",
                         (int)strlen("\n[打开应用工具调用成功]"));
            ctx_add_event("[打开应用工具调用成功]");
            ESP_LOGI(TAG, "app '%s' opened by the model", want);
        } else {
            reply_append("\n[打开应用失败：没有这个应用]",
                         (int)strlen("\n[打开应用失败：没有这个应用]"));
            ctx_add_event("[打开应用失败：没有这个应用]");
            ESP_LOGW(TAG, "app '%s' not found", want);
        }
    }
    s_tool_pending[0] = 0;
    if (ok && want_photo) {
        return chat_photo_round(ask);
    }
    return ok;
}

/* Second half of the agent turn: the model said it needs to see, so the photo is taken here,
 * base64 encoded, and returned as the result of the take_photo call it just made. The answer
 * streams into s_reply exactly like a normal reply. */
static bool chat_photo_round(const char *ask)
{
    /* tool_note_take_photo: show which tool runs, in its own colour, and switch the
     * panel to the working state so the wearer sees the agent act. */
    reply_append("\n工具：take_photo 拍照识别中", 36);
    set_state(TG_AI_WORK);
    uint8_t *jpg = NULL;
    int jw = 0, jh = 0;
    /* Full resolution: the sensor is 800x800 and the wearer asked for no downscaling. */
    const int jlen = tg_vision_jpeg(800, 90, &jpg, &jw, &jh);
    if (jlen <= 0 || jpg == NULL) {
        ESP_LOGW(TAG, "photo for the model failed");
        reply_append("\n[拍照工具调用失败]", 27);
        ctx_add_event("[拍照工具调用失败]");   /* chat_tool_failed_note */
        set_state(TG_AI_THINK);
        return false;
    }
    char *b64 = NULL;
    const int blen = tg_vision_base64(jpg, jlen, &b64);
    heap_caps_free(jpg);
    if (blen <= 0 || b64 == NULL) {
        ESP_LOGW(TAG, "base64 failed");
        return false;
    }
    ESP_LOGI(TAG, "photo for the model: %d bytes jpeg -> %d base64", jlen, blen);
    if (s_json == NULL || (size_t)blen + 4096 >= AI_JSON_CAP) {
        heap_caps_free(b64);
        return false;
    }

    size_t n = 0;
    char esc[1600];
    char prompt[512];
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"model\":\"%s\",\"stream\":true,\"messages\":[", s_model);
    /* Kept short on purpose: this round only has to describe what is in the picture. */
    snprintf(prompt, sizeof(prompt),
             "你戴着智能眼镜，刚用眼镜的摄像头拍了一张照片。用中文口语回答，"
             "只描述照片里真正看得见的东西，看不清就直说，不要编造，"
             "不要使用任何 Markdown 符号或列表，两三句话说完。");
    json_escape(esc, sizeof(esc), prompt);
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"role\":\"system\",\"content\":\"%s\"},", esc);
    json_escape(esc, sizeof(esc), ask);
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"role\":\"user\",\"content\":\"%s\"},", esc);
    /* The picture goes in a user message: Chat Completions documents image parts for user
     * messages, and this is also the shape the API accepts together with tool_calls. The
     * first call already decided to look, this one answers with what was seen. */
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n,
                          "{\"role\":\"user\",\"content\":["
                          "{\"type\":\"text\",\"text\":\"\xe8\xbf\x99\xe6\x98\xaf\xe6\x88\x91\xe5\x88\x9a\xe7\x94\xa8\xe7\x9c\xbc\xe9\x95\x9c\xe6\x91\x84\xe5\x83\x8f\xe5\xa4\xb4\xe6\x8b\x8d\xe7\x9a\x84\xe7\x85\xa7\xe7\x89\x87\xef\xbc\x8c\xe8\xaf\xb7\xe7\xbb\x93\xe5\x90\x88\xe7\x85\xa7\xe7\x89\x87\xe5\x9b\x9e\xe7\xad\x94\xe6\x88\x91\xe7\x9a\x84\xe9\x97\xae\xe9\xa2\x98\xe3\x80\x82\"},"
                          "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,");
    if (n + (size_t)blen + 64 >= AI_JSON_CAP) {
        heap_caps_free(b64);
        ESP_LOGE(TAG, "photo would overflow the request (%d bytes)", blen);
        return false;
    }
    memcpy(s_json + n, b64, (size_t)blen);
    n += (size_t)blen;
    heap_caps_free(b64);
    n += (size_t)snprintf(s_json + n, AI_JSON_CAP - n, "\"}}]}]}");

    conn_t c = { 0 };
    if (!conn_open(&c)) {
        return false;
    }
    chat_ctx_t cc = { 0 };
    const bool ok = post_sse(&c, "/v1/chat/completions", s_json, n, chat_delta, &cc, NULL);
    conn_close(&c);
    /* Leave a line the wearer can see and the model can read next turn. */
    if (ok) {
        reply_append("\n[拍照工具调用成功]", 27);
        ctx_add_event("[拍照工具调用成功]");
    } else {
        reply_append("\n[拍照工具调用失败]", 27);
        ctx_add_event("[拍照工具调用失败]");
    }
    s_reply_ver++;
    return ok;
}

/* ----------------------------------------------------------------- turns */
static void set_state(tg_ai_state_t st)
{
    s_state = st;
    tg_shell_ai_update((int)st, s_reply);
}

static bool says_exit(const char *t)
{
    static const char *words[] = { "再见", "拜拜", "好了", "退出", "不用了", "结束" };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strstr(t, words[i]) != NULL) {
            return true;
        }
    }
    return false;
}

/* Recording lands in this module's own PSRAM buffer: the assistant gets the memory it
 * needs (a 120 s turn is 3.8 MB) and hands it back when the session ends. */
static int16_t *s_rec_buf;
static int s_rec_cap;

extern void tg_shell_ai_level(int level);

/* Called from the recording loop with the level of the last 100 ms chunk. It animates
 * the orb and lets a gesture cut the recording short. */
static void on_record_level(int rms, void *user)
{
    (void)user;
    int level = rms / 30;              /* ~3000 rms is a full orb */
    if (level > 100) {
        level = 100;
    }
    tg_shell_ai_level(level);
    if (s_cancel) {
        tg_ai_cancel();                /* keep the flag set so the loop stops */
    }
}

static void rec_buf_reserve_impl(void);

/* The recording buffer is the largest allocation of a session. Reserving it at startup
 * means a turn never fails on fragmentation - the speech buffer used to fail to allocate
 * from the second turn on for exactly that reason. */
static void rec_buf_reserve_impl(void)
{
    if (s_rec_buf == NULL) {
        const size_t bytes = (size_t)AI_REC_FIRST_MS * 32;
        s_rec_buf = (int16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
        if (s_rec_buf == NULL) {
            ESP_LOGE(TAG, "no PSRAM for the recording buffer (%u bytes free)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        } else {
            s_rec_cap = (int)(bytes / sizeof(int16_t));
        }
    }
}

static const int16_t *record_speech_ex(int max_ms, int no_speech_ms, int *out_samples)
{
    const int cap = (16000 * max_ms) / 1000;
    if (s_rec_buf == NULL || s_rec_cap < cap) {
        if (s_rec_buf != NULL) {
            heap_caps_free(s_rec_buf);
        }
        s_rec_buf = psram_alloc((size_t)cap * sizeof(int16_t));
        s_rec_cap = (s_rec_buf != NULL) ? cap : 0;
    }
    if (s_rec_buf == NULL) {
        *out_samples = 0;
        return NULL;
    }
    /* Declare the need before touching the audio path: the manager brings the mic to 16 kHz and makes
     * sure the capture channel is open. An application (a media player, say) may have left the codec at
     * its own rate, which is why the second visit to the assistant used to record silence and time out. */
    if (!ai_claim_mic()) {
        *out_samples = 0;
        return NULL;
    }
    /* The previous turn's own answer is still in the ring buffer and its reverb in the room: without this the
     * second question was recognised as the first answer. Drain, let the speaker tail die, drain again. */
    tg_audio_drain(0);
    vTaskDelay(pdMS_TO_TICKS(280));
    tg_audio_drain(0);
    *out_samples = tg_audio_listen_ex(s_rec_buf, cap, 0, 1500, no_speech_ms,
                                     on_record_level, NULL);
    return s_rec_buf;
}

static void record_release(void)
{
    if (s_rec_buf != NULL) {
        heap_caps_free(s_rec_buf);
        s_rec_buf = NULL;
        s_rec_cap = 0;
    }
}

static void assistant_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "task up");
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        s_cancel = false;
        s_barge = false;
        s_running = true;
        int turns = 0;
        int misses = 0;   /* consecutive rounds where nothing was said */

        /* tg_ai_ask(): run one turn from typed text - no microphone. This is how the
         * answer path is tested from a PC, and it is the primitive a text input needs. */
        if (s_ask_text[0] != 0) {
            if (!config_load()) {
                s_ask_text[0] = 0;
                s_running = false;
                continue;
            }
            ctx_load();
            set_state(TG_AI_THINK);
            reply_reset();
            /* The transcript grows with every turn. reply_append drops text silently once
             * the buffer is full, which would swallow the next answer, so a fresh
             * transcript is started before that can happen. */
            if (s_reply_len > AI_REPLY_CAP - 2048) {
                reply_reset();
            }
            /* The transcript grows with every turn, and reply_append drops text once
             * the buffer is full - which would swallow the next answer unseen, so a
             * fresh transcript starts before that point. */
            reply_append("\n\n你：", strlen("\n\n你："));
            /* What the wearer just said is the newest news on the panel: show it. */
            tg_shell_ai_scroll_to_line(-1);
            reply_append(s_ask_text, strlen(s_ask_text));
            reply_append("\n\nAI：", strlen("\n\nAI："));
            tg_shell_ai_update(TG_AI_THINK, s_reply);
            char ask_copy[512];
            snprintf(ask_copy, sizeof(ask_copy), "%s", s_ask_text);
            s_ask_text[0] = 0;
            const int ask_speak_at = (int)s_reply_len;
            if (do_chat(ask_copy, s_reply, AI_REPLY_CAP)) {
                md_clean(s_reply + ask_speak_at);
                s_reply_len = (int)strlen(s_reply);
                s_reply_ver++;
                s_diag_reply = (int)s_reply_len;
                ctx_add('u', ask_copy);
                ctx_add('a', s_reply + ask_speak_at);
                tg_shell_ai_update(TG_AI_SPEAK, s_reply);
                set_state(TG_AI_SPEAK);
                const int64_t t0 = esp_timer_get_time();
                /* The sentences were queued while the answer streamed in; this waits for the
                 * speaker to finish so the page does not drop back to idle early. */
                ai_say_flush();
                /* A turn that opened an application does not wait for the last word: the screen goes
                 * to the application and the sentence finishes in the background, because the output
                 * belongs to the audio manager and not to this task. */
                if (!s_opened_app) {
                    ai_speak_wait();
                }
                s_diag_tts_ms = (int)((esp_timer_get_time() - t0) / 1000);
            } else {
                s_diag_err = 4;
            }
            tg_audio_idle();
            s_running = false;
            s_state = TG_AI_IDLE;
            tg_shell_ai_update(TG_AI_IDLE, s_reply);
            continue;
        }

        /* tg_ai_say(): speak a given text without asking the microphone. Used by the
         * test endpoint, and the primitive the system will use for notifications. */
        if (s_say[0] != 0) {
            if (!config_load()) {          /* the say path needs the key too */
                s_say[0] = 0;
                s_running = false;
                continue;
            }
            const int64_t t0 = esp_timer_get_time();
            set_state(TG_AI_SPEAK);
            reply_reset();
            reply_append(s_say, strlen(s_say));
            tg_shell_ai_update(TG_AI_SPEAK, s_reply);
            ai_say_feed(s_say, strlen(s_say));   /* 按句切分入队，和聊天回答走同一套朗读流水线 */
            s_say[0] = 0;
            ai_say_flush();
        ai_speak_wait();
            s_diag_tts_ms = (int)((esp_timer_get_time() - t0) / 1000);
            tg_audio_idle();
            s_running = false;
            s_state = TG_AI_IDLE;
            tg_shell_ai_update(TG_AI_IDLE, s_reply);
            continue;
        }

        if (!config_load()) {
            reply_reset();
            reply_append("缺少 deepseek_key", strlen("缺少 deepseek_key"));
            tg_shell_ai_update(TG_AI_SPEAK, s_reply);
            vTaskDelay(pdMS_TO_TICKS(2000));
            s_running = false;
            tg_shell_ai_update(TG_AI_IDLE, s_reply);
            continue;
        }

        /* A new session starts clean: the previous conversation is on the card for the
         * context file and on the panel for reading, and neither belongs to this one. */
        ctx_load();
        reply_reset();
        tg_shell_ai_update(TG_AI_IDLE, s_reply);
        tg_audio_chime();

        s_opened_app = false;
        s_open_when_done[0] = 0;
        while (turns < 3 && !s_cancel) {
            /* The previous answer stays on screen while listening: it used to be cleared
             * the moment the next round started, so the wearer never got to read it. */
            set_state(TG_AI_LISTEN);
            int got = 0;
            /* The first round waits for speech. In the follow-up rounds silence means the wearer
             * is reading the answer, so two seconds without a word ends the session quietly
             * instead of printing a second "I could not hear you". */
            const int64_t rec_t0 = esp_timer_get_time();
            const int16_t *pcm = record_speech_ex(turns == 0 ? AI_REC_FIRST_MS : AI_REC_NEXT_MS,
                                                  turns == 0 ? 6000 : 2000, &got);
            s_diag_rec_ms = (int)((esp_timer_get_time() - rec_t0) / 1000);
            s_diag_got = got;
            int rec_speech_ms = 0, rec_total_ms = 0;
            tg_audio_last_recording_ex(&s_diag_rec_peak, &s_diag_rec_mean,
                                       &rec_speech_ms, &rec_total_ms);
            tg_audio_rec_vad((int *)&s_diag_vad_floor, (int *)&s_diag_vad_thr);
            /* Almost no speech in the window: do not spend a request on it, and say so
             * instead of leaving the wearer wondering whether anything happened. */
            if (rec_speech_ms < 300) {
                /* One hint, not one per silent round: repeating it every few seconds pushed
                 * the answer off the panel and made it look as if the model had never
                 * replied. Two silent rounds end the session; the transcript stays. */
                s_diag_err = 6;
                if (turns > 0) {
                    /* Reading, not talking: leave without a word, straight to idle. */
                    break;
                }
                if (misses == 0) {
                    reply_append("\n没有听到你说话，请再说一次。",
                                 strlen("\n没有听到你说话，请再说一次。"));
                    tg_shell_ai_update(TG_AI_LISTEN, s_reply);
                }
                if (++misses >= 2) {
                    break;
                }
                continue;
            }
            s_diag_asr = -1;
            s_diag_err = 0;
            tg_shell_ai_level(0);
            if (s_cancel) {
                break;
            }
            if (got < 4800) {
                /* Nothing was said. The screen keeps the previous answer and the page
                 * stays in the listening state: clearing it here is what made a pause
                 * look like the conversation had ended. */
                if (++misses >= 12) {
                    break;                     /* give up only after a long silence */
                }
                continue;
            }

            set_state(TG_AI_THINK);
            s_ask[0] = 0;
            if (pcm == NULL) {
                break;
            }
            const int64_t asr_t0 = esp_timer_get_time();
            const bool asr_ok = do_asr((const char *)pcm, (size_t)got * sizeof(int16_t), s_ask,
                                       sizeof(s_ask));
            s_diag_asr_ms = (int)((esp_timer_get_time() - asr_t0) / 1000);
            if (!asr_ok) {
                s_diag_err = 2;
                if (misses == 0) {
                    reply_append("\n没听清，请再说一次。", strlen("\n没听清，请再说一次。"));
                    tg_shell_ai_update(TG_AI_LISTEN, s_reply);
                }
                if (++misses >= 2) {
                    break;
                }
                continue;                      /* keep the page, keep listening */
            }
            s_diag_asr = (int)strlen(s_ask);
            ESP_LOGI(TAG, "ask: %s", s_ask);
            if (s_cancel) {
                break;
            }
            if (says_exit(s_ask)) {
                break;
            }

            turns++;
            misses = 0;
            /* The transcript is never cleared inside a session: what was said earlier
             * stays on the panel (it scrolls) and the new turn is appended. Only the
             * status line at the top left changes while listening. */
            reply_append("\n\n你：", strlen("\n\n你："));
            reply_append(s_ask, strlen(s_ask));
            reply_append("\nAI：", strlen("\nAI："));
            /* The answer starts at its own first line, not at its end: the panel moves there and
             * then drifts down slowly, so the wearer reads from the beginning. */
            {
                int line = 0;
                for (const char *p = s_reply; *p != 0; p++) {
                    if (*p == '\n') {
                        line++;
                    }
                }
                tg_shell_ai_scroll_to_line(line > 0 ? line : 0);
            }
            const int speak_at = (int)s_reply_len;   /* the answer starts here */
            set_state(TG_AI_THINK);
            tg_shell_ai_update(TG_AI_THINK, s_reply);
            const int64_t llm_t0 = esp_timer_get_time();
            s_diag_first_ms = 0;
            if (!do_chat(s_ask, s_reply, AI_REPLY_CAP)) {
                s_diag_err = 4;
            }
            s_diag_llm_ms = (int)((esp_timer_get_time() - llm_t0) / 1000);
            /* The wearer asked to open an application and the model only promised it. Ask once more,
             * in plain words, naming the tool: a model that answers "好的，正在打开" without calling
             * anything leaves the wearer with a promise and no application. The retry is a normal
             * request - the model still decides the argument and makes the call itself. */
            if (s_open_when_done[0] == 0 && s_tool_pending[0] == 0 && !s_opened_app) {
                const char *w = s_ask;
                while (*w == ' ') {
                    w++;
                }
                const bool wants_open = (strncmp(w, "打开", 6) == 0) ||
                                        (strncmp(w, "启动", 6) == 0) ||
                                        (strncmp(w, "进入", 6) == 0);
                if (wants_open) {
                    char nudge[192];
                    snprintf(nudge, sizeof(nudge),
                             "请现在调用 open_app 工具打开%s", w + 6);
                    const int keep = s_reply_len;
                    s_tool_pending[0] = 0;
                    s_tool_args[0] = 0;
                    if (do_chat(nudge, s_reply + keep, (size_t)(AI_REPLY_CAP - keep))) {
                        ESP_LOGI(TAG, "open retry done, tool=%s", s_tool_pending);
                    }
                    s_reply[keep] = 0;          /* the retry text is not shown */
                    s_reply_len = keep;
                    s_reply_ver++;
                }
            }
            s_diag_reply = (int)s_reply_len;
            if (s_cancel) {
                break;
            }
            if (s_reply_len <= speak_at) {   /* the answer, not the transcript */
                reply_append("（没有返回内容）", strlen("（没有返回内容）"));
            }
            md_clean(s_reply + speak_at);      /* only the answer, not the transcript */
            s_reply_len = (int)strlen(s_reply);
            s_reply_ver++;
            ctx_add('u', s_ask);
            /* Only the answer belongs in the context. Storing the whole transcript
             * put every earlier turn, newlines and all, into a single assistant
             * entry; the next request then carried the conversation twice over and
             * kept growing, which is why the second question got no answer at all. */
            ctx_add('a', s_reply + speak_at);
            tg_shell_ai_update(TG_AI_SPEAK, s_reply);

            set_state(TG_AI_SPEAK);
            {
                const int64_t t0 = esp_timer_get_time();
                /* The answer was spoken sentence by sentence while it streamed; wait for the queue
             * so the page stays in the speaking state until the last word is out. A turn that opened
             * an application does not wait: the screen goes to the app and the sentence finishes in
             * the background, because the output belongs to the audio manager, not to this task. */
            ai_say_flush();
            if (!s_opened_app) {
                ai_speak_wait();
            }
            s_diag_tts_ms = (int)((esp_timer_get_time() - t0) / 1000);
            }
            s_barge = false;               /* consumed: back to listening */
            if (s_opened_app) {
                ESP_LOGI(TAG, "an application was opened: ending the turn without waiting for TTS");
                break;
            }
            tg_audio_idle();
            if (s_cancel) {
                break;
            }
            /* Listen again straight away. The text stays on the panel, so there is nothing
             * to wait for, and the pause made every follow-up question feel ignored. */
        }

        tg_audio_idle();
        tg_audio_release();
        record_release();
        ctx_clear_file();
        s_running = false;
        s_state = TG_AI_IDLE;
        /* Brute force: throw the audio path and the wake model away and rebuild both. The
         * microphone and the detector are measurably worse after a turn (a 1 kHz probe fell
         * from 219 to 149), and only a full bring-up restored them, so every finished turn
         * ends with one. */
        /* Hand the screen over BEFORE rebuilding the wake engine. The rebuild takes about two seconds
         * (audio restart, model destroy, model create) and it used to sit in front of the open, so the
         * wearer waited two extra seconds while the screen had nothing left to say. The engine is only
         * needed for the next wake word, and the assistant is done listening at this point. */
        ai_release_mic();          /* the turn is over; the wake engine may have the microphone back */

        if (s_open_when_done[0] != 0) {
            extern bool tg_shell_open_app_later(const char *id);
            ESP_LOGI(TAG, "asking the shell to open %s", s_open_when_done);
            tg_shell_open_app_later(s_open_when_done);
            s_open_when_done[0] = 0;
            /* No wake-engine rebuild here.
             *
             * The rebuild destroys and recreates the I2S path and the model - about two seconds of audio
             * teardown - and the application the shell is about to start takes that same audio path for
             * its own sound. The two collided whenever the request was "open something that plays", and
             * the board reset. The engine is not needed while an application owns the screen anyway, and
             * entering the menu rebuilds it (the same reason the menu asks for one after every visit). */
            ESP_LOGI(TAG, "wake engine rebuild skipped: an application is taking the screen");
        } else {
            tg_sr_restart();
        }
        /* keep the answer on screen; the wearer leaves with a gesture */
        tg_shell_ai_update(TG_AI_IDLE, s_reply);
        ESP_LOGI(TAG, "turn done, free heap %u", (unsigned)esp_get_free_heap_size());
    }
}

/* ---------------------------------------------------------------- public */
/* Called once from the shell at startup: the task stack and buffers come from internal
 * RAM, and by the time the first turn runs the heap is fragmented enough that a 28 KB
 * allocation fails, which left the assistant unable to start while the page stayed up. */
void tg_ai_init(void)
{
    ai_speak_init();
    if (s_reply == NULL) {
        s_reply = psram_alloc(AI_REPLY_CAP);
    }
    if (s_ctx == NULL) {
        s_ctx = psram_alloc(AI_CTX_CAP);
    }
    if (s_json == NULL) {
        s_json = psram_alloc(AI_JSON_CAP);
    }
    rec_buf_reserve_impl();
    if (s_task == NULL) {
        /* The stack goes to PSRAM: internal SRAM is the scarce resource on this board and
         * a 28 KB internal stack could not be allocated once the heap fragmented. */
        BaseType_t ok = xTaskCreateWithCaps(assistant_task, "tg_ai", AI_TASK_STACK, NULL,
                                           5, &s_task,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ok != pdPASS) {
            s_task = NULL;
        }
    }
    ESP_LOGI(TAG, "init: task %s, internal %u",
             s_task ? "up" : "FAILED", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

void tg_ai_start(void)
{
    if (s_reply == NULL) {
        s_reply = psram_alloc(AI_REPLY_CAP);
    }
    if (s_ctx == NULL) {
        s_ctx = psram_alloc(AI_CTX_CAP);
    }
    if (s_json == NULL) {
        s_json = psram_alloc(AI_JSON_CAP);
    }
    if (s_reply == NULL || s_ctx == NULL || s_json == NULL) {
        ESP_LOGE(TAG, "no memory for the assistant buffers");
        return;
    }
    if (s_task == NULL) {
        xTaskCreate(assistant_task, "tg_ai", AI_TASK_STACK, NULL, 5, &s_task);
    }
    if (s_running) {
        return;
    }
    ai_speak_clear();
    xTaskNotifyGive(s_task);
}

/* Start listening as if the wake word had been heard: used by the test endpoint and by a
 * future press-to-talk gesture, where the wearer should not have to say the word. */
/* Stop the spoken answer and listen again without ending the session: the wearer said the
 * wake word while it was talking. */
void tg_ai_barge_in(void)
{
    if (s_state == TG_AI_SPEAK || s_state == TG_AI_THINK) {
        s_barge = true;
    }
}

void tg_ai_listen_once(void)
{
    s_listen_once = true;
    tg_ai_start();
}

/* The wearer aimed the glasses and asked for a photo: the next question carries it. */
void tg_ai_attach_photo(void)
{
    s_attach_photo = 1;
    ESP_LOGI(TAG, "photo armed for the next question");
}

void tg_ai_ask(const char *text)
{
    if (text == NULL || text[0] == 0) {
        return;
    }
    /* A new question ends the previous turn instead of being swallowed by it.
     *
     * Field report: the first answer was still being spoken, the wearer swiped out and woke it again, and nothing
     * happened at all. tg_ai_start() refuses while a turn runs, so the new request vanished with no sign. Cancel and
     * let the old turn unwind first. */
    if (s_running) {
        s_cancel = true;
        ai_speak_clear();
        for (int i = 0; i < 60 && s_running; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        s_cancel = false;   /* the old turn is gone; leaving the flag set aborted the new one */
        ESP_LOGI(TAG, "ask: cancelled the previous turn (running=%d)", (int)s_running);
    }
    snprintf(s_ask_text, sizeof(s_ask_text), "%s", text);
    tg_ai_start();
}

void tg_ai_say(const char *text)
{
    if (text == NULL || text[0] == 0) {
        return;
    }
    snprintf(s_say, sizeof(s_say), "%s", text);
    tg_ai_start();
}


bool tg_ai_busy(void)
{
    return s_running;
}

/* Clear the cancel request once the old turn has really stopped.
 *
 * tg_ai_cancel() only raises the flag. If the turn finished on its own before the flag was seen, nothing ever cleared
 * it, and the next turn aborted the moment it started - which the wearer felt as "the wake word does not listen any
 * more" right after a barge-in. */
void tg_ai_cancel_reset(void)
{
    s_cancel = false;
}

void tg_ai_cancel(void)
{
    if (s_running) {
        s_cancel = true;
    }
    /* Barge-in: anything still queued to be spoken is dropped immediately. */
    ai_speak_clear();
}

bool tg_ai_running(void)
{
    return s_running;
}

tg_ai_state_t tg_ai_state(void)
{
    return s_state;
}

int tg_ai_state_int(void)
{
    return (int)s_state;
}

const char *tg_ai_text(void)
{
    return (s_reply != NULL) ? s_reply : "";
}

uint32_t tg_ai_text_version(void)
{
    return s_reply_ver;
}


int tg_ai_diag_rec_ms(void) { return s_diag_rec_ms; }
int tg_ai_diag_asr_ms(void) { return s_diag_asr_ms; }
int tg_ai_diag_first_ms(void) { return s_diag_first_ms; }
int tg_ai_diag_llm_ms(void) { return s_diag_llm_ms; }

int tg_ai_diag_tts_ms(void)
{
    return s_diag_tts_ms;
}

int tg_ai_diag_tts_bytes(void)
{
    return s_diag_tts_bytes;
}

int tg_ai_diag_tts_rate(void)
{
    return s_diag_tts_rate;
}

int tg_ai_diag_codec_rate(void)
{
    return s_diag_codec_rate;
}

int tg_ai_diag_vad_floor(void)
{
    return s_diag_vad_floor;
}

int tg_ai_diag_vad_thr(void)
{
    return s_diag_vad_thr;
}

int tg_ai_diag_rec_peak(void)
{
    return s_diag_rec_peak;
}

int tg_ai_diag_rec_mean(void)
{
    return s_diag_rec_mean;
}

void tg_ai_diag(int *got, int *asr, int *err, int *reply)
{
    *got = s_diag_got;
    *asr = s_diag_asr;
    *err = s_diag_err;
    *reply = s_diag_reply;
}

const char *tg_ai_tts_err(void)
{
    return s_tts_err;
}

int tg_ai_year(void)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    return tm_now.tm_year + 1900;
}

int tg_ai_diag_tls(void)
{
    return s_diag_tls;
}

void tg_ai_page_visible(bool visible)
{
    s_page_visible = visible;
    if (!visible && s_running) {
        s_cancel = true;
    }
}
