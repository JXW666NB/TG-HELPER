/*
 * tg_l2_music - online music player for the lamp (ESP32-S3, built-in TGAI).
 *
 * Multi-source aggregation: one voice request is searched across several providers,
 * the candidates are merged and ranked locally, then the first actually playable
 * stream is used (VIP / copyright results redirect to an HTML 404 page and are skipped).
 *
 * Providers currently enabled (all plain HTTP, no login, no TLS on the lamp):
 *   netease : public web search API + outer/url redirect to CDN MP3
 *   kuwo    : public search API (single-quoted JSON) + antiserver convert_url
 *   kugou   : mobile search API + getSongInfo playInfo (free tracks only)
 *
 * Not enabled (verified 2026-12-16):
 *   qq      : public vkey endpoint returns invalidq/retcode 405 without login; the
 *             QQ Music developer platform / TME Connect is partner-only.
 *   soda    : no public open API; web PC endpoints need login/signature and are unstable.
 *   Official NetEase sublicense / QQ TME adapters can be added behind the same
 *   song_t + resolve_open() abstraction once business credentials exist.
 *
 * Pipeline: gather() -> score/rank -> resolve_open() -> HTTP MP3 stream -> minimp3
 * (CC0) -> linear resample to 32 kHz mono -> tg_audio_music_write() mixer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/time.h>
#include <sys/select.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
#include "cJSON.h"

#include "tg_l2_music.h"
#include "tg_l2_audio.h"

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

static const char *TAG = "tg_music";

#define MUSIC_UA            "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0 Safari/537.36"
#define REF_NETEASE         "http://music.163.com/"
#define REF_KUWO            "http://www.kuwo.cn/"
#define REF_KUGOU           "http://m.kugou.com/"
#define KUWO_SEARCH_HOST    "search.kuwo.cn"
#define KUWO_ANTI_HOST      "antiserver.kuwo.cn"
#define KUGOU_SEARCH_HOST   "mobilecdn.kugou.com"
#define KUGOU_PLAY_HOST     "m.kugou.com"

#define MUSIC_LIMIT_NETEASE 8
#define MUSIC_LIMIT_KUWO    8
#define MUSIC_LIMIT_KUGOU   6
#define MUSIC_MAX_RESULTS   32
#define MUSIC_MAX_TRY       10
#define MUSIC_RATE          32000
#define MUSIC_TASK_STACK    24576

enum {
    SRC_NETEASE = 0,
    SRC_KUWO = 1,
    SRC_KUGOU = 2,
};

typedef struct {
    int source;
    char id[48];
    char name[96];
    char artist[48];
    int duration;      /* seconds, 0 = unknown */
} song_t;

typedef struct {
    int fd;
    int status;
    long content_len;
    bool chunked;
    bool eof;
    char ctype[48];
    char location[1024];
    uint8_t pre[2048];
    int pre_len;
    int pre_pos;
    int64_t body_got;
} http_resp_t;

static volatile int s_state = TG_MUSIC_STOPPED;
static volatile bool s_paused;
static volatile bool s_asr;
static volatile bool s_stop;
static volatile int s_mode = TG_MUSIC_MODE_SINGLE;   /* default: single loop (A) */
static volatile int s_skip_req;                      /* +1 next, -1 prev */
static char s_query[128];
static char s_title[96];
static char s_artist[48];
static char s_source[16];
static TaskHandle_t s_task;
static SemaphoreHandle_t s_lock;

static void set_state(int st)
{
    s_state = st;
}

static const char *mode_name(int mode)
{
    switch (mode) {
    case TG_MUSIC_MODE_SINGLE: return "single";
    case TG_MUSIC_MODE_LIST: return "list";
    case TG_MUSIC_MODE_ORDER: return "order";
    default: return "unknown";
    }
}

/* ------------------------------------------------------------------ utils */

static const char *source_name(int source)
{
    switch (source) {
    case SRC_NETEASE: return "netease";
    case SRC_KUWO: return "kuwo";
    case SRC_KUGOU: return "kugou";
    default: return "unknown";
    }
}

static void copy_utf8(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = 0;
    if (src == NULL) {
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void trim_ws(char *s)
{
    if (s == NULL) {
        return;
    }
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (p != s) {
        memmove(s, p, strlen(p) + 1);
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = 0;
    }
}

static void url_encode(const char *src, char *dst, size_t cap)
{
    static const char *hex = "0123456789ABCDEF";
    size_t w = 0;
    if (cap == 0) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; p && *p; p++) {
        const unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            if (w + 1 < cap) {
                dst[w++] = (char)c;
            }
        } else {
            if (w + 3 >= cap) {
                break;
            }
            dst[w++] = '%';
            dst[w++] = hex[c >> 4];
            dst[w++] = hex[c & 0x0F];
        }
    }
    dst[w] = 0;
}

static bool is_audio_ctype(const char *ct)
{
    return ct != NULL && strncasecmp(ct, "audio/", 6) == 0;
}

static bool contains_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL || needle[0] == 0) {
        return false;
    }
    const size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, n) == 0) {
            return true;
        }
    }
    return false;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode HTML entities, \uXXXX and doubled backslashes from Kuwo/other JSON. */
static void unescape_text(char *dst, size_t cap, const char *src)
{
    size_t w = 0;
    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = 0;
    if (src == NULL) {
        return;
    }
    for (const char *p = src; *p && w + 1 < cap;) {
        if (*p == '&') {
            if (strncmp(p, "&nbsp;", 6) == 0) { dst[w++] = ' '; p += 6; continue; }
            if (strncmp(p, "&amp;", 5) == 0) { dst[w++] = '&'; p += 5; continue; }
            if (strncmp(p, "&lt;", 4) == 0) { dst[w++] = '<'; p += 4; continue; }
            if (strncmp(p, "&gt;", 4) == 0) { dst[w++] = '>'; p += 4; continue; }
            if (strncmp(p, "&quot;", 6) == 0) { dst[w++] = '"'; p += 6; continue; }
            if (strncmp(p, "&#39;", 5) == 0) { dst[w++] = '\''; p += 5; continue; }
            if (strncmp(p, "&apos;", 6) == 0) { dst[w++] = '\''; p += 6; continue; }
            if (strncmp(p, "&#x27;", 6) == 0) { dst[w++] = '\''; p += 6; continue; }
        }
        if (p[0] == '\\') {
            const char *q = p;
            int bs = 0;
            while (*q == '\\') {
                q++;
                bs++;
            }
            if (q[0] == 'u' && hexval(q[1]) >= 0 && hexval(q[2]) >= 0 &&
                hexval(q[3]) >= 0 && hexval(q[4]) >= 0) {
                unsigned cp = (unsigned)((hexval(q[1]) << 12) | (hexval(q[2]) << 8) |
                                         (hexval(q[3]) << 4) | hexval(q[4]));
                if (cp < 0x80) {
                    dst[w++] = (char)cp;
                } else if (cp < 0x800 && w + 2 < cap) {
                    dst[w++] = (char)(0xC0 | (cp >> 6));
                    dst[w++] = (char)(0x80 | (cp & 0x3F));
                } else if (w + 3 < cap) {
                    dst[w++] = (char)(0xE0 | (cp >> 12));
                    dst[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    dst[w++] = (char)(0x80 | (cp & 0x3F));
                }
                p = q + 5;
                continue;
            }
            if (bs >= 2) {
                for (int i = 0; i < bs / 2 && w + 1 < cap; i++) {
                    dst[w++] = '\\';
                }
                p = q;
                continue;
            }
            if (q[0] != 0 && w + 1 < cap) {
                dst[w++] = q[0];
                p = q + 1;
                continue;
            }
        }
        dst[w++] = *p++;
    }
    dst[w] = 0;
}

/* --------------------------------------------------------------- HTTP I/O */

static int tcp_connect(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%d", port);
    int err = getaddrinfo(host, portstr, &hints, &res);
    if (err != 0 || res == NULL) {
        ESP_LOGW(TAG, "dns %s failed: %d", host, err);
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGW(TAG, "socket failed");
        freeaddrinfo(res);
        return -1;
    }
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    bool ok = (rc == 0);
    if (rc < 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval wtv;
        wtv.tv_sec = timeout_ms / 1000;
        wtv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(fd + 1, NULL, &wfds, NULL, &wtv);
        if (rc > 0) {
            int soerr = 0;
            socklen_t slen = sizeof(soerr);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen);
            ok = (soerr == 0);
        }
    }
    fcntl(fd, F_SETFL, flags);
    freeaddrinfo(res);
    if (!ok) {
        ESP_LOGW(TAG, "connect %s:%d failed (rc=%d errno=%d)", host, port, rc, errno);
        close(fd);
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

static int send_all(int fd, const void *data, int len)
{
    const uint8_t *p = (const uint8_t *)data;
    int done = 0;
    while (done < len) {
        int n = send(fd, p + done, len - done, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            return -1;
        }
        done += n;
    }
    return 0;
}

/* Read status line + headers; body bytes read together are kept in r->pre. */
static int http_read_head(http_resp_t *r)
{
    uint8_t buf[4096];
    int len = 0;
    int hdr_end = -1;
    while (len < (int)sizeof(buf)) {
        /* Small chunks: body bytes read along with the header must fit in r->pre. */
        int chunk = 512;
        if (chunk > (int)sizeof(buf) - len) {
            chunk = (int)sizeof(buf) - len;
        }
        int n = recv(r->fd, buf + len, chunk, 0);
        if (n <= 0) {
            break;
        }
        len += n;
        for (int i = 3; i < len; i++) {
            if (buf[i - 3] == '\r' && buf[i - 2] == '\n' && buf[i - 1] == '\r' && buf[i] == '\n') {
                hdr_end = i + 1;
                break;
            }
        }
        if (hdr_end > 0) {
            break;
        }
    }
    if (hdr_end < 0) {
        ESP_LOGW(TAG, "http: no header (%d bytes)", len);
        return -1;
    }
    int body_len = len - hdr_end;
    r->pre_len = 0;
    r->pre_pos = 0;
    if (body_len > 0) {
        if (body_len > (int)sizeof(r->pre)) {
            body_len = (int)sizeof(r->pre);
        }
        memcpy(r->pre, buf + hdr_end, body_len);
        r->pre_len = body_len;
    }
    buf[hdr_end] = 0;
    r->status = 0;
    char *p = (char *)buf;
    char *eol = strstr(p, "\r\n");
    if (eol == NULL) {
        return -1;
    }
    *eol = 0;
    if (strncmp(p, "HTTP/", 5) == 0) {
        const char *sp = strchr(p, ' ');
        if (sp != NULL) {
            r->status = atoi(sp + 1);
        }
    }
    p = eol + 2;
    while (p < (char *)buf + hdr_end) {
        eol = strstr(p, "\r\n");
        if (eol == NULL || eol == p) {
            break;
        }
        *eol = 0;
        char *colon = strchr(p, ':');
        if (colon != NULL) {
            *colon = 0;
            char *val = colon + 1;
            while (*val == ' ' || *val == '\t') {
                val++;
            }
            if (strcasecmp(p, "Location") == 0) {
                copy_utf8(r->location, sizeof(r->location), val);
            } else if (strcasecmp(p, "Content-Type") == 0) {
                copy_utf8(r->ctype, sizeof(r->ctype), val);
            } else if (strcasecmp(p, "Content-Length") == 0) {
                r->content_len = strtol(val, NULL, 10);
            } else if (strcasecmp(p, "Transfer-Encoding") == 0) {
                if (contains_ci(val, "chunked")) {
                    r->chunked = true;
                }
            }
        }
        p = eol + 2;
    }
    return 0;
}

static int http_open(const char *host, int port, const char *method, const char *path,
                     const char *body, const char *ctype, const char *referer,
                     int timeout_ms, http_resp_t *r)
{
    memset(r, 0, sizeof(*r));
    r->fd = -1;
    r->content_len = -1;
    /* Static request buffer: only the single music task issues HTTP requests. */
    static char head[2816];
    if (referer == NULL) {
        referer = REF_NETEASE;
    }
    int n;
    if (body != NULL) {
        n = snprintf(head, sizeof(head),
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nReferer: %s\r\n"
                     "Accept: */*\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
                     "Connection: close\r\n\r\n%s",
                     method, path, host, MUSIC_UA, referer,
                     ctype ? ctype : "application/x-www-form-urlencoded",
                     (int)strlen(body), body);
    } else {
        n = snprintf(head, sizeof(head),
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nReferer: %s\r\n"
                     "Accept: */*\r\nConnection: close\r\n\r\n",
                     method, path, host, MUSIC_UA, referer);
    }
    if (n <= 0 || n >= (int)sizeof(head)) {
        ESP_LOGW(TAG, "http: request too long (%d)", n);
        return -1;
    }
    int fd = tcp_connect(host, port, timeout_ms);
    if (fd < 0) {
        return -1;
    }
    r->fd = fd;
    if (send_all(fd, head, n) != 0) {
        ESP_LOGW(TAG, "http: send failed");
        close(fd);
        r->fd = -1;
        return -1;
    }
    if (http_read_head(r) != 0) {
        close(fd);
        r->fd = -1;
        return -1;
    }
    return 0;
}

static void http_close(http_resp_t *r)
{
    if (r != NULL && r->fd >= 0) {
        close(r->fd);
    }
    if (r != NULL) {
        r->fd = -1;
    }
}

static int dechunk(const uint8_t *raw, int raw_len, char *out, int cap)
{
    int pos = 0, w = 0;
    while (pos < raw_len) {
        int size = 0, digits = 0;
        while (pos < raw_len) {
            const uint8_t c = raw[pos++];
            if (c == ';') {
                /* chunk extension: skip to end of line */
                while (pos < raw_len && raw[pos] != '\n') {
                    pos++;
                }
                if (pos < raw_len) {
                    pos++;
                }
                break;
            }
            if (c == '\r' || c == '\n') {
                /* consume the whole line ending (CRLF or LF) before chunk data */
                while (pos < raw_len && (raw[pos] == '\r' || raw[pos] == '\n')) {
                    pos++;
                }
                break;
            }
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else {
                while (pos < raw_len && raw[pos] != '\n') {
                    pos++;
                }
                if (pos < raw_len) {
                    pos++;
                }
                break;
            }
            size = size * 16 + v;
            digits++;
        }
        if (digits == 0 || size <= 0) {
            break;
        }
        if (pos + size > raw_len) {
            size = raw_len - pos;
        }
        int n = size;
        if (w + n > cap - 1) {
            n = cap - 1 - w;
        }
        if (n > 0) {
            memcpy(out + w, raw + pos, n);
            w += n;
        }
        pos += size;
        while (pos < raw_len && (raw[pos] == '\r' || raw[pos] == '\n')) {
            pos++;
        }
    }
    out[w] = 0;
    return w;
}

static int read_body_all(http_resp_t *r, char *out, int cap)
{
    int n = 0;
    if (r->pre_len > 0) {
        n = r->pre_len;
        if (n > cap - 1) {
            n = cap - 1;
        }
        memcpy(out, r->pre, n);
        r->body_got = r->pre_len;
    }
    if (r->chunked) {
        uint8_t *raw = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (raw == NULL) {
            return -1;
        }
        int rn = 0;
        if (n > 0) {
            memcpy(raw, r->pre, n);
            rn = n;
        }
        while (rn < cap - 1) {
            int got = recv(r->fd, raw + rn, cap - 1 - rn, 0);
            if (got <= 0) {
                break;
            }
            rn += got;
        }
        int dn = dechunk(raw, rn, out, cap);
        heap_caps_free(raw);
        return dn;
    }
    while (n < cap - 1) {
        if (r->content_len > 0 && r->body_got >= r->content_len) {
            break;
        }
        int want = cap - 1 - n;
        if (r->content_len > 0 && want > (int)(r->content_len - r->body_got)) {
            want = (int)(r->content_len - r->body_got);
        }
        int got = recv(r->fd, out + n, want, 0);
        if (got <= 0) {
            break;
        }
        n += got;
        r->body_got += got;
    }
    out[n] = 0;
    return n;
}

static int stream_read(http_resp_t *r, uint8_t *out, int cap)
{
    int n = 0;
    if (r->pre_pos < r->pre_len) {
        int take = r->pre_len - r->pre_pos;
        if (take > cap) {
            take = cap;
        }
        memcpy(out, r->pre + r->pre_pos, take);
        r->pre_pos += take;
        r->body_got += take;
        n += take;
    }
    int idle = 0;
    while (n < cap) {
        if (r->content_len > 0 && r->body_got >= r->content_len) {
            break;
        }
        int want = cap - n;
        if (r->content_len > 0 && want > (int)(r->content_len - r->body_got)) {
            want = (int)(r->content_len - r->body_got);
        }
        int got = recv(r->fd, out + n, want, 0);
        if (got > 0) {
            n += got;
            r->body_got += got;
            idle = 0;
            if (r->content_len > 0 && r->body_got >= r->content_len) {
                break;
            }
            if (n >= 1024) {
                break;
            }
            continue;
        }
        if (got == 0) {
            r->eof = true;
            break;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (n > 0) {
                break;
            }
            if (++idle >= 3) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        r->eof = true;
        break;
    }
    return n;
}

/* ----------------------------------------------------------- NetEase search */

static int search_netease(const char *query, song_t *songs, int max)
{
    char enc[384];
    url_encode(query, enc, sizeof(enc));
    char form[512];
    snprintf(form, sizeof(form), "s=%s&type=1&offset=0&total=true&limit=%d", enc, MUSIC_LIMIT_NETEASE);

    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(http_resp_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return 0;
    }
    r->fd = -1;
    if (http_open("music.163.com", 80, "POST", "/api/search/get/web", form,
                  "application/x-www-form-urlencoded", REF_NETEASE, 4500, r) != 0) {
        ESP_LOGW(TAG, "search netease: open failed");
        heap_caps_free(r);
        return 0;
    }
    char *body = (char *)heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        http_close(r);
        heap_caps_free(r);
        return 0;
    }
    int n = read_body_all(r, body, 32768);
    int http_status = r->status;
    http_close(r);
    heap_caps_free(r);
    if (n <= 0) {
        ESP_LOGW(TAG, "search netease: empty body (status %d)", http_status);
        heap_caps_free(body);
        return 0;
    }
    cJSON *root = cJSON_Parse(body);
    heap_caps_free(body);
    if (root == NULL) {
        ESP_LOGW(TAG, "search netease: json parse failed (%d bytes)", n);
        return 0;
    }
    int count = 0;
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *arr = result ? cJSON_GetObjectItem(result, "songs") : NULL;
    if (arr != NULL && cJSON_IsArray(arr)) {
        int total = cJSON_GetArraySize(arr);
        for (int i = 0; i < total && count < max && count < MUSIC_LIMIT_NETEASE; i++) {
            cJSON *s = cJSON_GetArrayItem(arr, i);
            if (s == NULL) {
                continue;
            }
            cJSON *id = cJSON_GetObjectItem(s, "id");
            cJSON *name = cJSON_GetObjectItem(s, "name");
            if (!cJSON_IsNumber(id) || !cJSON_IsString(name) || name->valuestring == NULL ||
                name->valuestring[0] == 0) {
                continue;
            }
            song_t *dst = &songs[count];
            memset(dst, 0, sizeof(*dst));
            dst->source = SRC_NETEASE;
            snprintf(dst->id, sizeof(dst->id), "%lu", (unsigned long)cJSON_GetNumberValue(id));
            copy_utf8(dst->name, sizeof(dst->name), name->valuestring);
            cJSON *artists = cJSON_GetObjectItem(s, "artists");
            if (artists != NULL && cJSON_IsArray(artists)) {
                cJSON *a0 = cJSON_GetArrayItem(artists, 0);
                cJSON *an = a0 ? cJSON_GetObjectItem(a0, "name") : NULL;
                if (cJSON_IsString(an) && an->valuestring != NULL) {
                    copy_utf8(dst->artist, sizeof(dst->artist), an->valuestring);
                }
            }
            if (dst->artist[0] == 0) {
                copy_utf8(dst->artist, sizeof(dst->artist), "未知");
            }
            cJSON *dur = cJSON_GetObjectItem(s, "duration");
            if (cJSON_IsNumber(dur)) {
                dst->duration = (int)(cJSON_GetNumberValue(dur) / 1000.0);
            }
            count++;
        }
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "search netease '%s' -> %d", query, count);
    return count;
}

/* -------------------------------------------------------------- Kuwo search
 * The Kuwo search endpoint returns PHP-array-like text with single-quoted keys
 * and values (e.g. {'MUSICRID':'MUSIC_123','SONGNAME':'...'}), not strict JSON.
 * Parse the records directly to avoid a large cJSON DOM in internal RAM.
 */

static const char *find_bounded(const char *start, const char *end, const char *needle)
{
    const size_t nlen = strlen(needle);
    if (nlen == 0 || start == NULL || end == NULL) {
        return NULL;
    }
    for (const char *p = start; p + nlen <= end; p++) {
        if (memcmp(p, needle, nlen) == 0) {
            return p;
        }
    }
    return NULL;
}

static bool kuwo_field(const char *rec, const char *end, const char *key, char *out, size_t cap)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "'%s':'", key);
    const char *p = find_bounded(rec, end, pat);
    if (p == NULL) {
        return false;
    }
    p += strlen(pat);
    if (p >= end) {
        return false;
    }
    char raw[192];
    size_t w = 0;
    while (p < end && *p) {
        if (*p == '\\' && p + 1 < end) {
            if (w + 2 < sizeof(raw)) {
                raw[w++] = *p;
                raw[w++] = p[1];
            }
            p += 2;
            continue;
        }
        if (*p == '\'') {
            break;
        }
        if (w + 1 < sizeof(raw)) {
            raw[w++] = *p;
        }
        p++;
    }
    raw[w] = 0;
    unescape_text(out, cap, raw);
    trim_ws(out);
    return out[0] != 0;
}

static bool kuwo_parse_record(const char *rec, const char *end, song_t *dst)
{
    char id[48] = "";
    char name[128] = "";
    char artist[64] = "";
    char dur[16] = "";
    char online[8] = "";
    if (!kuwo_field(rec, end, "MUSICRID", id, sizeof(id))) {
        return false;
    }
    if (!kuwo_field(rec, end, "SONGNAME", name, sizeof(name))) {
        if (!kuwo_field(rec, end, "NAME", name, sizeof(name))) {
            return false;
        }
    }
    kuwo_field(rec, end, "ARTIST", artist, sizeof(artist));
    kuwo_field(rec, end, "DURATION", dur, sizeof(dur));
    kuwo_field(rec, end, "ONLINE", online, sizeof(online));
    if (online[0] == '0') {
        return false;
    }
    memset(dst, 0, sizeof(*dst));
    dst->source = SRC_KUWO;
    copy_utf8(dst->id, sizeof(dst->id), id);
    copy_utf8(dst->name, sizeof(dst->name), name);
    if (artist[0] == 0) {
        copy_utf8(dst->artist, sizeof(dst->artist), "未知");
    } else {
        copy_utf8(dst->artist, sizeof(dst->artist), artist);
    }
    dst->duration = atoi(dur);
    return dst->id[0] != 0 && dst->name[0] != 0;
}

static int search_kuwo(const char *query, song_t *songs, int max)
{
    char enc[384];
    url_encode(query, enc, sizeof(enc));
    char path[640];
    snprintf(path, sizeof(path),
             "/r.s?all=%s&ft=music&itemset=web_2013&client=kt&pn=0&rn=%d&rformat=json&encoding=utf8",
             enc, MUSIC_LIMIT_KUWO);
    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(http_resp_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return 0;
    }
    r->fd = -1;
    if (http_open(KUWO_SEARCH_HOST, 80, "GET", path, NULL, NULL, REF_KUWO, 4500, r) != 0) {
        ESP_LOGW(TAG, "search kuwo: open failed");
        heap_caps_free(r);
        return 0;
    }
    char *body = (char *)heap_caps_malloc(65536, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        http_close(r);
        heap_caps_free(r);
        return 0;
    }
    int n = read_body_all(r, body, 65536);
    int http_status = r->status;
    http_close(r);
    heap_caps_free(r);
    if (n <= 0) {
        ESP_LOGW(TAG, "search kuwo: empty body (status %d)", http_status);
        heap_caps_free(body);
        return 0;
    }
    int count = 0;
    const char *p = strstr(body, "abslist");
    if (p != NULL) {
        p = strchr(p, '[');
    }
    if (p != NULL) {
        p++;
        int depth = 0;
        const char *rec = NULL;
        for (; *p != 0 && count < max && count < MUSIC_LIMIT_KUWO; p++) {
            if (*p == '{') {
                if (depth == 0) {
                    rec = p;
                }
                depth++;
            } else if (*p == '}') {
                if (depth > 0) {
                    depth--;
                    if (depth == 0 && rec != NULL) {
                        if (kuwo_parse_record(rec, p + 1, &songs[count])) {
                            count++;
                        }
                        rec = NULL;
                    }
                }
            }
        }
    }
    heap_caps_free(body);
    ESP_LOGI(TAG, "search kuwo '%s' -> %d", query, count);
    return count;
}

/* ------------------------------------------------------------- Kugou search */

/* Lightweight JSON record parsing: Kugou search responses can be ~60-100 KB
 * (mostly unused fields), so avoid building a cJSON DOM in internal RAM. */
static bool json_field_str(const char *rec, const char *end, const char *key, char *out, size_t cap)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = find_bounded(rec, end, pat);
    if (p == NULL) {
        return false;
    }
    p += strlen(pat);
    char raw[256];
    size_t w = 0;
    while (p < end && *p) {
        if (*p == '\\' && p + 1 < end) {
            if (w + 2 < sizeof(raw)) {
                raw[w++] = *p;
                raw[w++] = p[1];
            }
            p += 2;
            continue;
        }
        if (*p == '"') {
            break;
        }
        if (w + 1 < sizeof(raw)) {
            raw[w++] = *p;
        }
        p++;
    }
    raw[w] = 0;
    unescape_text(out, cap, raw);
    trim_ws(out);
    return out[0] != 0;
}

static int json_field_int(const char *rec, const char *end, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = find_bounded(rec, end, pat);
    if (p == NULL) {
        return 0;
    }
    p += strlen(pat);
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    int v = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        p++;
    }
    return v;
}

static bool kugou_parse_record(const char *rec, const char *end, song_t *dst)
{
    char hash[64] = "";
    char name[128] = "";
    char artist[64] = "";
    if (!json_field_str(rec, end, "hash", hash, sizeof(hash)) ||
        !json_field_str(rec, end, "songname", name, sizeof(name))) {
        return false;
    }
    if (!json_field_str(rec, end, "singername", artist, sizeof(artist))) {
        copy_utf8(artist, sizeof(artist), "未知");
    }
    memset(dst, 0, sizeof(*dst));
    dst->source = SRC_KUGOU;
    copy_utf8(dst->id, sizeof(dst->id), hash);
    copy_utf8(dst->name, sizeof(dst->name), name);
    copy_utf8(dst->artist, sizeof(dst->artist), artist);
    dst->duration = json_field_int(rec, end, "duration");
    return dst->id[0] != 0 && dst->name[0] != 0;
}

static int search_kugou(const char *query, song_t *songs, int max)
{
    char enc[384];
    url_encode(query, enc, sizeof(enc));
    char path[640];
    snprintf(path, sizeof(path),
             "/api/v3/search/song?format=json&keyword=%s&page=1&pagesize=%d&showtype=1",
             enc, MUSIC_LIMIT_KUGOU);
    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(http_resp_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return 0;
    }
    r->fd = -1;
    if (http_open(KUGOU_SEARCH_HOST, 80, "GET", path, NULL, NULL, REF_KUGOU, 4500, r) != 0) {
        ESP_LOGW(TAG, "search kugou: open failed");
        heap_caps_free(r);
        return 0;
    }
    char *body = (char *)heap_caps_malloc(131072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        http_close(r);
        heap_caps_free(r);
        return 0;
    }
    int n = read_body_all(r, body, 131072);
    int http_status = r->status;
    http_close(r);
    heap_caps_free(r);
    if (n <= 0) {
        ESP_LOGW(TAG, "search kugou: empty body (status %d)", http_status);
        heap_caps_free(body);
        return 0;
    }
    int count = 0;
    const char *p = strstr(body, "\"info\"");
    if (p != NULL) {
        p = strchr(p, '[');
    }
    if (p != NULL) {
        p++;
        int depth = 0;
        bool instr = false;
        bool esc = false;
        const char *rec = NULL;
        for (; *p != 0 && count < max && count < MUSIC_LIMIT_KUGOU; p++) {
            const char c = *p;
            if (instr) {
                if (esc) {
                    esc = false;
                } else if (c == '\\') {
                    esc = true;
                } else if (c == '"') {
                    instr = false;
                }
                continue;
            }
            if (c == '"') {
                instr = true;
            } else if (c == '{') {
                if (depth == 0) {
                    rec = p;
                }
                depth++;
            } else if (c == '}') {
                if (depth > 0) {
                    depth--;
                    if (depth == 0 && rec != NULL) {
                        if (kugou_parse_record(rec, p + 1, &songs[count])) {
                            count++;
                        }
                        rec = NULL;
                    }
                }
            }
        }
    }
    heap_caps_free(body);
    ESP_LOGI(TAG, "search kugou '%s' -> %d", query, count);
    return count;
}

/* --------------------------------------------------------- gather + ranking */

static void gather(const char *query, song_t *songs, int cap, int *out_count)
{
    int n = 0;
    n += search_netease(query, songs + n, cap - n);
    n += search_kuwo(query, songs + n, cap - n);
    n += search_kugou(query, songs + n, cap - n);
    *out_count = n;
}

static int split_tokens(const char *query, char tokens[][32], int max)
{
    int n = 0;
    const char *p = query;
    while (*p && n < max) {
        bool sep = (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n');
        if (!sep && (unsigned char)p[0] == 0xE3 && (unsigned char)p[1] == 0x80 &&
            (unsigned char)p[2] == 0x80) {
            sep = true;
        }
        if (sep) {
            p += ((unsigned char)*p == 0xE3) ? 3 : 1;
            continue;
        }
        size_t w = 0;
        while (*p) {
            if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
                break;
            }
            if ((unsigned char)p[0] == 0xE3 && (unsigned char)p[1] == 0x80 &&
                (unsigned char)p[2] == 0x80) {
                break;
            }
            if (w + 1 < 32) {
                tokens[n][w++] = *p;
            }
            p++;
        }
        tokens[n][w] = 0;
        if (w > 0) {
            n++;
        }
    }
    if (n == 0 && query[0] != 0) {
        copy_utf8(tokens[0], 32, query);
        n = 1;
    }
    return n;
}

static int score_song(const song_t *s, const char *query, char tokens[][32], int nt,
                      int *name_hits, int *artist_hits)
{
    int nh = 0, ah = 0;
    for (int i = 0; i < nt; i++) {
        if (contains_ci(s->name, tokens[i])) {
            nh++;
        }
        if (contains_ci(s->artist, tokens[i])) {
            ah++;
        }
    }
    int score = nh * 10 + ah * 18;
    if (query[0] != 0 && contains_ci(s->name, query)) {
        score += 4;
    }
    if (query[0] != 0 && contains_ci(s->artist, query)) {
        score += 4;
    }
    static const char *bad_words[] = {
        "伴奏", "ktv", "纯音乐", "钢琴", "吉他", "片段", "搞笑", "铃声",
        "网友", "改编", "翻唱", "cover", "remix", "dj", "串烧", "混音",
    };
    for (size_t i = 0; i < sizeof(bad_words) / sizeof(bad_words[0]); i++) {
        if (contains_ci(s->name, bad_words[i])) {
            score -= 12;
        }
    }
    static const char *live_words[] = {"live", "现场", "演唱会"};
    for (size_t i = 0; i < sizeof(live_words) / sizeof(live_words[0]); i++) {
        if (contains_ci(s->name, live_words[i])) {
            score -= 2;
        }
    }
    static const char *medley_words[] = {"+", "演唱会", "串烧", "联唱", "组曲", "金曲"};
    for (size_t i = 0; i < sizeof(medley_words) / sizeof(medley_words[0]); i++) {
        if (contains_ci(s->name, medley_words[i])) {
            score -= 8;
        }
    }
    if (s->duration > 600) {
        score -= 8;
    }
    if (s->source == SRC_NETEASE) {
        score += 3;
    } else if (s->source == SRC_KUWO) {
        score += 1;
    } else {
        score -= 1;
    }
    *name_hits = nh;
    *artist_hits = ah;
    return score;
}

/* ------------------------------------------------------- stream resolution */

typedef struct {
    char host[96];
    char path[1024];
} url_t;

static bool parse_http_url(const char *url, url_t *u)
{
    memset(u, 0, sizeof(*u));
    if (url == NULL || strncmp(url, "http://", 7) != 0) {
        return false;
    }
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    size_t hlen;
    if (slash == NULL) {
        hlen = strlen(p);
        copy_utf8(u->host, sizeof(u->host), p);
        copy_utf8(u->path, sizeof(u->path), "/");
    } else {
        hlen = (size_t)(slash - p);
        if (hlen >= sizeof(u->host)) {
            return false;
        }
        memcpy(u->host, p, hlen);
        u->host[hlen] = 0;
        copy_utf8(u->path, sizeof(u->path), slash);
    }
    char *colon = strchr(u->host, ':');
    if (colon != NULL) {
        *colon = 0;
    }
    return u->host[0] != 0 && u->path[0] != 0;
}

/* Kuwo / Kugou CDNs also answer plain HTTP; convert https:// to http://. */
static bool url_to_http(const char *url, char *out, size_t cap)
{
    if (url == NULL || out == NULL || cap == 0) {
        return false;
    }
    if (strncmp(url, "https://", 8) == 0) {
        snprintf(out, cap, "http://%s", url + 8);
    } else if (strncmp(url, "http://", 7) == 0) {
        copy_utf8(out, cap, url);
    } else {
        return false;
    }
    return true;
}

static bool open_url_stream(const char *url, const char *referer, http_resp_t *out)
{
    char current[1024];
    if (!url_to_http(url, current, sizeof(current))) {
        return false;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        url_t u;
        if (!parse_http_url(current, &u)) {
            return false;
        }
        http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (r == NULL) {
            return false;
        }
        r->fd = -1;
        if (http_open(u.host, 80, "GET", u.path, NULL, NULL, referer, 7000, r) != 0) {
            heap_caps_free(r);
            return false;
        }
        if (r->status == 200 && is_audio_ctype(r->ctype) && !r->chunked) {
            struct timeval tv;
            tv.tv_sec = 2;
            tv.tv_usec = 0;
            setsockopt(r->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            *out = *r;
            heap_caps_free(r);
            return true;
        }
        if (r->status >= 300 && r->status < 400 && r->location[0] != 0 &&
            r->location[0] != 'h') {
            /* relative redirect not handled */
            http_close(r);
            heap_caps_free(r);
            return false;
        }
        if (r->status >= 300 && r->status < 400 && r->location[0] != 0) {
            char next[1024];
            if (url_to_http(r->location, next, sizeof(next))) {
                copy_utf8(current, sizeof(current), next);
                http_close(r);
                heap_caps_free(r);
                continue;
            }
        }
        ESP_LOGI(TAG, "stream http %d ctype '%s'", r->status, r->ctype);
        http_close(r);
        heap_caps_free(r);
        return false;
    }
    return false;
}

static bool open_netease_stream(const char *song_id, http_resp_t *out)
{
    char path[96];
    snprintf(path, sizeof(path), "/song/media/outer/url?id=%s.mp3", song_id);
    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return false;
    }
    if (http_open("music.163.com", 80, "GET", path, NULL, NULL, REF_NETEASE, 7000, r) != 0) {
        heap_caps_free(r);
        return false;
    }
    ESP_LOGI(TAG, "outer id=%s -> status %d ctype '%s' loc=%.80s", song_id, r->status, r->ctype, r->location);
    if (r->status == 200 && is_audio_ctype(r->ctype)) {
        *out = *r;
        heap_caps_free(r);
        return true;
    }
    if (r->status < 300 || r->status >= 400 || r->location[0] == 0) {
        http_close(r);
        heap_caps_free(r);
        return false;
    }
    char loc[1024];
    copy_utf8(loc, sizeof(loc), r->location);
    http_close(r);
    heap_caps_free(r);
    char httpurl[1024];
    if (!url_to_http(loc, httpurl, sizeof(httpurl))) {
        ESP_LOGI(TAG, "id=%s redirect target not plain http: %.80s", song_id, loc);
        return false;
    }
    url_t u;
    if (!parse_http_url(httpurl, &u)) {
        return false;
    }
    r = (http_resp_t *)heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return false;
    }
    if (http_open(u.host, 80, "GET", u.path, NULL, NULL, REF_NETEASE, 7000, r) != 0) {
        heap_caps_free(r);
        return false;
    }
    ESP_LOGI(TAG, "stream host=%s status %d ctype '%s' len=%ld", u.host, r->status, r->ctype,
             (long)r->content_len);
    if (r->status != 200 || !is_audio_ctype(r->ctype) || r->chunked) {
        http_close(r);
        heap_caps_free(r);
        return false;
    }
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(r->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    *out = *r;
    heap_caps_free(r);
    return true;
}

static bool open_kuwo_stream(const char *rid, http_resp_t *out)
{
    char path[160];
    snprintf(path, sizeof(path),
             "/anti.s?type=convert_url&format=mp3&response=url&rid=%s&br=128kmp3", rid);
    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return false;
    }
    if (http_open(KUWO_ANTI_HOST, 80, "GET", path, NULL, NULL, REF_KUWO, 5000, r) != 0) {
        heap_caps_free(r);
        return false;
    }
    char url[1024];
    int n = read_body_all(r, url, sizeof(url));
    int status = r->status;
    http_close(r);
    heap_caps_free(r);
    if (n <= 0) {
        ESP_LOGI(TAG, "kuwo %s: empty convert_url (status %d)", rid, status);
        return false;
    }
    trim_ws(url);
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        ESP_LOGI(TAG, "kuwo %s: no url (%.60s)", rid, url);
        return false;
    }
    return open_url_stream(url, REF_KUWO, out);
}

static bool open_kugou_stream(const char *hash, http_resp_t *out)
{
    char path[128];
    snprintf(path, sizeof(path), "/app/i/getSongInfo.php?cmd=playInfo&hash=%s", hash);
    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return false;
    }
    if (http_open(KUGOU_PLAY_HOST, 80, "GET", path, NULL, NULL, REF_KUGOU, 5000, r) != 0) {
        heap_caps_free(r);
        return false;
    }
    char *body = (char *)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        http_close(r);
        heap_caps_free(r);
        return false;
    }
    int n = read_body_all(r, body, 8192);
    int status = r->status;
    http_close(r);
    heap_caps_free(r);
    if (n <= 0) {
        ESP_LOGI(TAG, "kugou %s: empty playInfo (status %d)", hash, status);
        heap_caps_free(body);
        return false;
    }
    cJSON *root = cJSON_Parse(body);
    heap_caps_free(body);
    if (root == NULL) {
        ESP_LOGI(TAG, "kugou %s: playInfo parse failed", hash);
        return false;
    }
    char url[1024] = "";
    cJSON *u = cJSON_GetObjectItem(root, "url");
    if (cJSON_IsString(u) && u->valuestring != NULL) {
        copy_utf8(url, sizeof(url), u->valuestring);
    }
    char err[64] = "";
    cJSON *e = cJSON_GetObjectItem(root, "error");
    if (cJSON_IsString(e) && e->valuestring != NULL) {
        copy_utf8(err, sizeof(err), e->valuestring);
    }
    cJSON_Delete(root);
    if (url[0] == 0) {
        ESP_LOGI(TAG, "kugou %s: not playable (%s)", hash, err[0] ? err : "no url");
        return false;
    }
    return open_url_stream(url, REF_KUGOU, out);
}

static bool resolve_open(const song_t *s, http_resp_t *out)
{
    switch (s->source) {
    case SRC_NETEASE:
        return open_netease_stream(s->id, out);
    case SRC_KUWO:
        return open_kuwo_stream(s->id, out);
    case SRC_KUGOU:
        return open_kugou_stream(s->id, out);
    default:
        return false;
    }
}

/* ------------------------------------------------------------ resampling */

typedef struct {
    int16_t *mono;
    int mono_len;
    int mono_cap;
    double pos;
    int16_t *out;
    int out_cap;
    int out_len;
} resampler_t;

static bool write_pcm(const int16_t *pcm, int n)
{
    int pos = 0;
    while (pos < n) {
        if (s_stop || s_skip_req != 0) {
            return false;
        }
        if (s_paused || s_asr) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        int w = tg_audio_music_write(pcm + pos, n - pos);
        if (w > 0) {
            pos += w;
        } else if (w < 0) {
            /* mixer unavailable is fatal: end the session instead of spinning */
            s_stop = true;
            return false;
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    return true;
}

static bool rs_flush(resampler_t *rs)
{
    if (rs->out_len <= 0) {
        return true;
    }
    bool ok = write_pcm(rs->out, rs->out_len);
    rs->out_len = 0;
    return ok;
}

static bool rs_feed(resampler_t *rs, const int16_t *pcm, int samples, int channels, int hz)
{
    if (samples <= 0 || channels < 1 || channels > 2 || hz < 8000 || hz > 48000) {
        return true;
    }
    for (int i = 0; i < samples; i++) {
        int32_t v = (channels == 2) ? (((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2) : pcm[i];
        if (rs->mono_len >= rs->mono_cap) {
            break;
        }
        rs->mono[rs->mono_len++] = (int16_t)v;
    }
    const double step = (double)hz / (double)MUSIC_RATE;
    const int out_reserve = 2;
    while (rs->pos + 1.0 < (double)rs->mono_len) {
        int i = (int)rs->pos;
        double frac = rs->pos - (double)i;
        if (i < 0 || i >= rs->mono_len) {
            break;
        }
        double val = (double)rs->mono[i] * (1.0 - frac) + (double)rs->mono[i + 1] * frac;
        if (val > 32767.0) val = 32767.0;
        if (val < -32768.0) val = -32768.0;
        rs->out[rs->out_len++] = (int16_t)(val + (val >= 0 ? 0.5 : -0.5));
        rs->pos += step;
        if (rs->out_len >= rs->out_cap - out_reserve) {
            if (!rs_flush(rs)) {
                return false;
            }
        }
    }
    int drop = (int)rs->pos;
    if (drop > 0) {
        if (drop > rs->mono_len) {
            drop = rs->mono_len;
        }
        memmove(rs->mono, rs->mono + drop, (size_t)(rs->mono_len - drop) * sizeof(int16_t));
        rs->mono_len -= drop;
        rs->pos -= (double)drop;
    }
    return rs_flush(rs);
}

/* ------------------------------------------------------------ track session */

enum {
    TRACK_END = 0,
    TRACK_STOP,
    TRACK_SKIP_NEXT,
    TRACK_SKIP_PREV,
};

static void rs_reset(resampler_t *rs)
{
    rs->mono_len = 0;
    rs->pos = 0.0;
    rs->out_len = 0;
}

/* Decode one MP3 stream until EOF / stop / next / prev. */
static int play_track(mp3dec_t *dec, uint8_t *in, int16_t *pcm, resampler_t *rs,
                      http_resp_t *st, int *frames_out, int *bytes_out)
{
    int in_len = 0;
    bool eof = false;
    int frames = 0;
    int64_t bytes = 0;
    while (!s_stop && s_skip_req == 0) {
        if (s_paused || s_asr) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (in_len < 4096 && !eof) {
            int got = stream_read(st, in + in_len, 8192 - in_len);
            if (got > 0) {
                in_len += got;
                bytes += got;
            } else {
                eof = true;
            }
        }
        if (in_len == 0) {
            break;
        }
        bool did = false;
        while (in_len > 0 && !s_stop && s_skip_req == 0) {
            if (s_paused || s_asr) {
                break;
            }
            mp3dec_frame_info_t info;
            memset(&info, 0, sizeof(info));
            int samples = mp3dec_decode_frame(dec, in, in_len, pcm, &info);
            int consume = info.frame_bytes;
            if (consume <= 0) {
                break;
            }
            if (consume > in_len) {
                consume = in_len;
            }
            memmove(in, in + consume, (size_t)(in_len - consume));
            in_len -= consume;
            did = true;
            if (samples > 0) {
                frames++;
                if (!rs_feed(rs, pcm, samples, info.channels, info.hz)) {
                    break;
                }
            }
            if (in_len < 2048) {
                break;
            }
        }
        if (s_stop || s_skip_req != 0) {
            break;
        }
        if (s_paused || s_asr) {
            continue;
        }
        if (eof) {
            if (in_len == 0 || (!did && in_len < 4096)) {
                break;
            }
        } else if (!did && in_len >= 4096) {
            memmove(in, in + 2048, (size_t)(in_len - 2048));
            in_len -= 2048;
        }
    }
    if (!s_stop && s_skip_req == 0) {
        rs_flush(rs);
    }
    *frames_out = frames;
    *bytes_out = (int)bytes;
    if (s_stop) {
        return TRACK_STOP;
    }
    if (s_skip_req > 0) {
        return TRACK_SKIP_NEXT;
    }
    if (s_skip_req < 0) {
        return TRACK_SKIP_PREV;
    }
    return TRACK_END;
}

/* Try to resolve/open candidate idx; mark it bad on failure. */
static bool open_candidate(song_t *songs, const int *order, int idx, bool *bad, http_resp_t *st)
{
    const song_t *c = &songs[order[idx]];
    ESP_LOGI(TAG, "try [%s] %s - %s", source_name(c->source), c->name, c->artist);
    if (resolve_open(c, st)) {
        bad[idx] = false;
        return true;
    }
    ESP_LOGI(TAG, "skip unplayable [%s] id=%s", source_name(c->source), c->id);
    bad[idx] = true;
    return false;
}

/* Pick next playable candidate.
 * start<0: initial scan in ranked order (0..no-1).
 * start>=0: move dir (+1/-1) steps; wrap cycles all candidates including start. */
static int pick_candidate(song_t *songs, const int *order, int no, bool *bad,
                          int start, int dir, bool wrap, int max_attempts, http_resp_t *st)
{
    int tried = 0;
    for (int k = 1;; k++) {
        int idx;
        if (start < 0) {
            idx = k - 1;
            if (idx >= no) {
                break;
            }
        } else if (wrap) {
            if (k > no) {
                break;
            }
            idx = start + dir * k;
            idx %= no;
            if (idx < 0) {
                idx += no;
            }
        } else {
            idx = start + dir * k;
            if (idx < 0 || idx >= no) {
                break;
            }
        }
        if (bad[idx]) {
            continue;
        }
        if (tried >= max_attempts) {
            break;
        }
        tried++;
        if (open_candidate(songs, order, idx, bad, st)) {
            return idx;
        }
    }
    return -1;
}

static void publish_track(song_t *songs, const int *order, int idx, http_resp_t *st)
{
    const song_t *c = &songs[order[idx]];
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100));
    }
    copy_utf8(s_title, sizeof(s_title), c->name);
    copy_utf8(s_artist, sizeof(s_artist), c->artist);
    copy_utf8(s_source, sizeof(s_source), source_name(c->source));
    s_state = s_paused ? TG_MUSIC_PAUSED : TG_MUSIC_PLAYING;
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
    ESP_LOGI(TAG, "playing: [%s] %s - %s (mode=%s, len=%ld)", source_name(c->source), c->name,
             c->artist, mode_name(s_mode), (long)st->content_len);
}

/* ---------------------------------------------------------------- worker */

static void music_task(void *arg)
{
    (void)arg;
    char *query = (char *)heap_caps_malloc(sizeof(s_query), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    song_t *songs = (song_t *)heap_caps_calloc(MUSIC_MAX_RESULTS, sizeof(song_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    http_resp_t *st = (http_resp_t *)heap_caps_calloc(1, sizeof(http_resp_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mp3dec_t *dec = (mp3dec_t *)heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *in = (uint8_t *)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *pcm = (int16_t *)heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    resampler_t rs;
    memset(&rs, 0, sizeof(rs));
    rs.mono_cap = 4096;
    rs.out_cap = 2048;
    rs.mono = (int16_t *)heap_caps_malloc(rs.mono_cap * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    rs.out = (int16_t *)heap_caps_malloc(rs.out_cap * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (query == NULL) {
        set_state(TG_MUSIC_ERROR);
        goto cleanup;
    }
    if (st != NULL) {
        st->fd = -1;
    }
    if (songs == NULL || st == NULL || dec == NULL || in == NULL || pcm == NULL ||
        rs.mono == NULL || rs.out == NULL) {
        ESP_LOGE(TAG, "music: out of memory");
        set_state(TG_MUSIC_ERROR);
        goto cleanup;
    }
    copy_utf8(query, sizeof(s_query), s_query);
    mp3dec_init(dec);

    int count = 0;
    gather(query, songs, MUSIC_MAX_RESULTS, &count);
    if (count <= 0) {
        ESP_LOGW(TAG, "music: no search results for '%s'", query);
        set_state(TG_MUSIC_ERROR);
        goto cleanup;
    }

    /* Rank all providers' candidates by title/artist match, source and version quality. */
    char tokens[8][32];
    int nt = split_tokens(query, tokens, 8);
    int score[MUSIC_MAX_RESULTS];
    int nh[MUSIC_MAX_RESULTS];
    int ah[MUSIC_MAX_RESULTS];
    int order[MUSIC_MAX_RESULTS];
    int max_nh = 0;
    for (int i = 0; i < count; i++) {
        if (songs[i].duration > 0 && songs[i].duration < 45) {
            score[i] = -9999;
            nh[i] = 0;
            ah[i] = 0;
            continue;
        }
        score[i] = score_song(&songs[i], query, tokens, nt, &nh[i], &ah[i]);
        if (nh[i] > max_nh) {
            max_nh = nh[i];
        }
    }
    int no = 0;
    for (int i = 0; i < count; i++) {
        if (score[i] <= -9000) {
            continue;
        }
        if (max_nh > 0 && nh[i] == 0) {
            continue;       /* there is a real title match; drop "other songs by the artist" */
        }
        if (nh[i] == 0 && ah[i] == 0 && nt > 0) {
            continue;
        }
        order[no++] = i;
    }
    for (int i = 1; i < no; i++) {
        int key = order[i];
        int j = i - 1;
        while (j >= 0) {
            int prev = order[j];
            bool less = score[prev] < score[key];
            if (score[prev] == score[key]) {
                less = songs[prev].source > songs[key].source;
            }
            if (!less) {
                break;
            }
            order[j + 1] = prev;
            j--;
        }
        order[j + 1] = key;
    }
    if (no == 0) {
        ESP_LOGW(TAG, "music: no relevant candidates for '%s'", query);
        set_state(TG_MUSIC_ERROR);
        goto cleanup;
    }
    for (int i = 0; i < no && i < 8; i++) {
        const song_t *c = &songs[order[i]];
        ESP_LOGI(TAG, "cand[%d] [%s] score=%d nh=%d ah=%d %s - %s (%ds)", i, source_name(c->source),
                 score[order[i]], nh[order[i]], ah[order[i]], c->name, c->artist, c->duration);
    }

    bool bad[MUSIC_MAX_RESULTS];
    memset(bad, 0, sizeof(bad));
    int cur = pick_candidate(songs, order, no, bad, -1, +1, false, MUSIC_MAX_TRY, st);
    if (cur < 0 || s_stop) {
        ESP_LOGW(TAG, "music: no playable result for '%s'", query);
        set_state(s_stop ? TG_MUSIC_STOPPED : TG_MUSIC_ERROR);
        goto cleanup;
    }
    publish_track(songs, order, cur, st);
    while (!s_stop) {
        rs_reset(&rs);
        tg_audio_music_reset();
        tg_audio_music_set_stopped(0);
        tg_audio_music_set_paused(s_paused ? 1 : 0, s_asr ? 1 : 0);
        int frames = 0;
        int bytes = 0;
        const int why = play_track(dec, in, pcm, &rs, st, &frames, &bytes);
        ESP_LOGI(TAG, "music end: frames=%d bytes=%d why=%d stop=%d mode=%s", frames, bytes, why,
                 (int)s_stop, mode_name(s_mode));
        http_close(st);
        if (s_stop || why == TRACK_STOP) {
            break;
        }
        int skip = (why == TRACK_SKIP_NEXT) ? 1 : (why == TRACK_SKIP_PREV) ? -1 : 0;
        s_skip_req = 0;
        int next = -1;
        if (skip != 0) {
            next = pick_candidate(songs, order, no, bad, cur, skip, true, no, st);
        } else if (s_mode == TG_MUSIC_MODE_SINGLE) {
            if (open_candidate(songs, order, cur, bad, st)) {
                next = cur;
            } else {
                next = pick_candidate(songs, order, no, bad, cur, +1, true, no, st);
            }
        } else if (s_mode == TG_MUSIC_MODE_LIST) {
            next = pick_candidate(songs, order, no, bad, cur, +1, true, no, st);
        } else {
            next = pick_candidate(songs, order, no, bad, cur, +1, false, no, st);
        }
        if (s_stop) {
            http_close(st);
            break;
        }
        if (next < 0) {
            if (why == TRACK_END && skip == 0 && s_mode == TG_MUSIC_MODE_ORDER) {
                ESP_LOGI(TAG, "order end: no more tracks");
                set_state(TG_MUSIC_STOPPED);
            } else {
                ESP_LOGW(TAG, "no playable next track");
                set_state(TG_MUSIC_ERROR);
            }
            break;
        }
        cur = next;
        publish_track(songs, order, cur, st);
    }
    if (s_stop) {
        tg_audio_music_set_stopped(1);
        set_state(TG_MUSIC_STOPPED);
    }

cleanup:
    if (st != NULL) {
        http_close(st);
        heap_caps_free(st);
    }
    if (songs != NULL) heap_caps_free(songs);
    if (dec != NULL) heap_caps_free(dec);
    if (in != NULL) heap_caps_free(in);
    if (pcm != NULL) heap_caps_free(pcm);
    if (rs.mono != NULL) heap_caps_free(rs.mono);
    if (rs.out != NULL) heap_caps_free(rs.out);
    if (query != NULL) heap_caps_free(query);
    ESP_LOGI(TAG, "music task exit (stack free=%u internal=%u largest=%u)",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100));
    }
    s_task = NULL;
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
    vTaskDelete(NULL);
}

void tg_l2_music_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        ESP_LOGI(TAG, "music init (multi-source: netease/kuwo/kugou + minimp3)");
    }
}

static void wait_task_gone(int timeout_ms)
{
    const int64_t t0 = esp_timer_get_time();
    while (s_task != NULL && (esp_timer_get_time() - t0) < (int64_t)timeout_ms * 1000) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

bool tg_l2_music_play(const char *query)
{
    if (query == NULL || query[0] == 0) {
        return false;
    }
    tg_l2_music_init();
    if (s_task != NULL) {
        s_stop = true;
        s_skip_req = 0;
        tg_audio_music_set_stopped(1);
        wait_task_gone(4000);
        if (s_task != NULL) {
            ESP_LOGW(TAG, "play: previous task still running");
            s_stop = false;
            return false;
        }
    }
    copy_utf8(s_query, sizeof(s_query), query);
    s_stop = false;
    s_skip_req = 0;
    s_paused = false;
    s_title[0] = 0;
    s_artist[0] = 0;
    s_source[0] = 0;
    set_state(TG_MUSIC_SEARCHING);
    tg_audio_music_reset();
    tg_audio_music_set_stopped(0);
    tg_audio_music_set_paused(0, s_asr ? 1 : 0);
    if (xTaskCreate(music_task, "music", MUSIC_TASK_STACK, NULL, 4, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "music task create failed (internal=%u largest=%u psram=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        s_task = NULL;
        set_state(TG_MUSIC_ERROR);
        return false;
    }
    const int64_t t0 = esp_timer_get_time();
    while ((esp_timer_get_time() - t0) < 25000000LL) {
        int st = s_state;
        if (st == TG_MUSIC_PLAYING || st == TG_MUSIC_ERROR || st == TG_MUSIC_STOPPED) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return s_state == TG_MUSIC_PLAYING;
}

int tg_l2_music_control(const char *action)
{
    if (action == NULL) {
        return s_state;
    }
    if (strcmp(action, "pause") == 0) {
        if (s_state == TG_MUSIC_PLAYING) {
            s_paused = true;
            tg_audio_music_set_paused(1, s_asr ? 1 : 0);
            set_state(TG_MUSIC_PAUSED);
        }
    } else if (strcmp(action, "resume") == 0) {
        if (s_state == TG_MUSIC_PAUSED) {
            s_paused = false;
            tg_audio_music_set_paused(0, s_asr ? 1 : 0);
            set_state(TG_MUSIC_PLAYING);
        }
    } else if (strcmp(action, "toggle") == 0) {
        if (s_state == TG_MUSIC_PLAYING) {
            tg_l2_music_control("pause");
        } else if (s_state == TG_MUSIC_PAUSED) {
            tg_l2_music_control("resume");
        }
    } else if (strcmp(action, "next") == 0 || strcmp(action, "prev") == 0) {
        if (s_state == TG_MUSIC_PLAYING || s_state == TG_MUSIC_PAUSED) {
            s_paused = false;
            s_skip_req = (action[0] == 'n') ? 1 : -1;
            tg_audio_music_set_paused(0, s_asr ? 1 : 0);
            set_state(TG_MUSIC_PLAYING);
        }
    } else if (strcmp(action, "stop") == 0) {
        s_stop = true;
        s_skip_req = 0;
        s_paused = false;
        tg_audio_music_set_stopped(1);
        wait_task_gone(4000);
        set_state(TG_MUSIC_STOPPED);
    } else if (strcmp(action, "status") == 0) {
        /* no change */
    }
    return s_state;
}

bool tg_l2_music_toggle(void)
{
    if (s_state == TG_MUSIC_PLAYING) {
        tg_l2_music_control("pause");
        return true;
    }
    if (s_state == TG_MUSIC_PAUSED) {
        tg_l2_music_control("resume");
        return true;
    }
    return false;
}

int tg_l2_music_status(char *title, size_t title_cap, char *artist, size_t artist_cap, int *state)
{
    int st = s_state;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(50));
    }
    if (title != NULL && title_cap > 0) {
        copy_utf8(title, title_cap, s_title);
    }
    if (artist != NULL && artist_cap > 0) {
        copy_utf8(artist, artist_cap, s_artist);
    }
    st = s_state;
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
    if (state != NULL) {
        *state = st;
    }
    return st;
}

void tg_l2_music_source(char *source, size_t source_cap)
{
    if (source == NULL || source_cap == 0) {
        return;
    }
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(50));
    }
    copy_utf8(source, source_cap, s_source);
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

int tg_l2_music_mode_set(const char *mode)
{
    if (mode == NULL) {
        return -1;
    }
    int m = -1;
    if (strcmp(mode, "single") == 0 || strcmp(mode, "one") == 0 ||
        strcmp(mode, "单曲循环") == 0 || strcmp(mode, "单曲") == 0) {
        m = TG_MUSIC_MODE_SINGLE;
    } else if (strcmp(mode, "list") == 0 || strcmp(mode, "loop") == 0 ||
               strcmp(mode, "列表循环") == 0 || strcmp(mode, "列表") == 0 ||
               strcmp(mode, "全部循环") == 0) {
        m = TG_MUSIC_MODE_LIST;
    } else if (strcmp(mode, "order") == 0 || strcmp(mode, "sequence") == 0 ||
               strcmp(mode, "顺序播放") == 0 || strcmp(mode, "顺序") == 0 ||
               strcmp(mode, "列表播放") == 0) {
        m = TG_MUSIC_MODE_ORDER;
    }
    if (m >= 0) {
        s_mode = m;
        ESP_LOGI(TAG, "mode -> %s", mode_name(m));
    }
    return m;
}

int tg_l2_music_mode_get(void)
{
    return s_mode;
}

void tg_l2_music_mode_name(int mode, char *name, size_t name_cap)
{
    copy_utf8(name, name_cap, mode_name(mode));
}

void tg_l2_music_asr_begin(void)
{
    s_asr = true;
    tg_audio_music_set_paused(s_paused ? 1 : 0, 1);
    ESP_LOGI(TAG, "asr begin: music held");
}

void tg_l2_music_asr_end(void)
{
    s_asr = false;
    tg_audio_music_set_paused(s_paused ? 1 : 0, 0);
    ESP_LOGI(TAG, "asr end: music resume (paused=%d, state=%d)", (int)s_paused, s_state);
}
