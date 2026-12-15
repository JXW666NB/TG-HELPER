/*
 * tg_l2_music - online music player for the lamp (ESP32-S3, built-in TGAI).
 *
 * Pipeline:
 *   search: POST http://music.163.com/api/search/get/web  (plain HTTP)
 *   stream: GET  http://music.163.com/song/media/outer/url?id=<id>.mp3 -> 302 CDN -> MP3
 *   decode: minimp3 (CC0, single header) -> 16 kHz mono PCM
 *   output: tg_audio_music_write() -> mixer in tg_l2_audio.c (TTS ducks music; ASR pauses it)
 *
 * Only free/playable results are used: VIP tracks that redirect to an HTML 404 page are
 * skipped and the next search result is tried. No API key or TLS is needed.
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

#define MUSIC_HOST        "music.163.com"
#define MUSIC_PORT        80
#define MUSIC_UA          "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0 Safari/537.36"
#define MUSIC_REFERER     "http://music.163.com/"
#define MUSIC_SEARCH_PATH "/api/search/get/web"
#define MUSIC_LIMIT       10
#define MUSIC_MAX_TRY     5
#define MUSIC_RATE        32000
#define MUSIC_TASK_STACK  24576

typedef struct {
    unsigned long id;
    char name[96];
    char artist[48];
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
static char s_query[128];
static char s_title[96];
static char s_artist[48];
static TaskHandle_t s_task;
static SemaphoreHandle_t s_lock;

/* ------------------------------------------------------------------ utils */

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
            n--;          /* do not cut in the middle of a UTF-8 sequence */
        }
    }
    memcpy(dst, src, n);
    dst[n] = 0;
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
    if (ct == NULL) {
        return false;
    }
    return strncasecmp(ct, "audio/", 6) == 0;
}

static bool contains_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL) {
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

static void set_state(int st)
{
    s_state = st;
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
        /* Small chunks: body bytes read along with the header must fit in r->pre
         * (a search JSON can be several KB; one 4 KB recv would silently drop the
         * middle of the body). */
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
        if (eol == NULL) {
            break;
        }
        if (eol == p) {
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
                     const char *body, const char *ctype, int timeout_ms, http_resp_t *r)
{
    memset(r, 0, sizeof(*r));
    r->fd = -1;
    r->content_len = -1;
    /* Static request buffer: only the single music task issues HTTP requests, and
     * keeping 2.8 KB out of the task stack matters on this build (internal RAM). */
    static char head[2816];
    int n;
    if (body != NULL) {
        n = snprintf(head, sizeof(head),
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nReferer: %s\r\n"
                     "Accept: */*\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
                     "Connection: close\r\n\r\n%s",
                     method, path, host, MUSIC_UA, MUSIC_REFERER,
                     ctype ? ctype : "application/x-www-form-urlencoded",
                     (int)strlen(body), body);
    } else {
        n = snprintf(head, sizeof(head),
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nReferer: %s\r\n"
                     "Accept: */*\r\nConnection: close\r\n\r\n",
                     method, path, host, MUSIC_UA, MUSIC_REFERER);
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
    if (r->fd >= 0) {
        close(r->fd);
    }
    r->fd = -1;
}

static int dechunk(const uint8_t *raw, int raw_len, char *out, int cap)
{
    int pos = 0, w = 0;
    while (pos < raw_len) {
        int size = 0, digits = 0;
        while (pos < raw_len) {
            const uint8_t c = raw[pos++];
            if (c == '\r' || c == '\n') {
                break;
            }
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;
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
        if (pos + 1 < raw_len && raw[pos] == '\r' && raw[pos + 1] == '\n') {
            pos += 2;
        }
    }
    out[w] = 0;
    return w;
}

/* Read a full (small) response body, e.g. the search JSON. */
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
        /* chunked search responses: read raw until close, then dechunk */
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

/* Read from the MP3 stream body (content-length based; CDN responses have it). */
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

/* ------------------------------------------------------------ search API */

static int search_songs(const char *query, song_t *songs, int max)
{
    char enc[384];
    url_encode(query, enc, sizeof(enc));
    char form[512];
    snprintf(form, sizeof(form), "s=%s&type=1&offset=0&total=true&limit=%d", enc, MUSIC_LIMIT);

    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(http_resp_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return 0;
    }
    r->fd = -1;
    if (http_open(MUSIC_HOST, MUSIC_PORT, "POST", MUSIC_SEARCH_PATH, form,
                  "application/x-www-form-urlencoded", 7000, r) != 0) {
        ESP_LOGW(TAG, "search: open failed");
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
        ESP_LOGW(TAG, "search: empty body (status %d)", http_status);
        heap_caps_free(body);
        return 0;
    }
    cJSON *root = cJSON_Parse(body);
    heap_caps_free(body);
    if (root == NULL) {
        ESP_LOGW(TAG, "search: json parse failed (%d bytes)", n);
        return 0;
    }
    int count = 0;
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *arr = result ? cJSON_GetObjectItem(result, "songs") : NULL;
    if (arr != NULL && cJSON_IsArray(arr)) {
        int total = cJSON_GetArraySize(arr);
        for (int i = 0; i < total && count < max; i++) {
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
            dst->id = (unsigned long)cJSON_GetNumberValue(id);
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
            ESP_LOGI(TAG, "search[%d]: id=%lu %s - %s", count, dst->id, dst->name, dst->artist);
            count++;
        }
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "search '%s' -> %d songs", query, count);
    return count;
}

/* ------------------------------------------------------- stream URL helper */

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
        *colon = 0;       /* NetEase CDN always uses port 80 here */
    }
    return u->host[0] != 0 && u->path[0] != 0;
}

/* GET outer URL -> follow 302 -> verify audio/mpeg; returns open body stream. */
static bool open_stream(unsigned long song_id, http_resp_t *out)
{
    char path[96];
    snprintf(path, sizeof(path), "/song/media/outer/url?id=%lu.mp3", song_id);
    http_resp_t *r = (http_resp_t *)heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return false;
    }
    if (http_open(MUSIC_HOST, MUSIC_PORT, "GET", path, NULL, NULL, 7000, r) != 0) {
        heap_caps_free(r);
        return false;
    }
    ESP_LOGI(TAG, "outer id=%lu -> status %d ctype '%s' loc=%.80s", song_id, r->status, r->ctype, r->location);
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
    url_t u;
    if (!parse_http_url(loc, &u)) {
        ESP_LOGI(TAG, "id=%lu redirect target not plain http: %.80s", song_id, loc);
        return false;
    }
    r = (http_resp_t *)heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        return false;
    }
    if (http_open(u.host, 80, "GET", u.path, NULL, NULL, 7000, r) != 0) {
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
        if (s_stop) {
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

/* Append decoded interleaved PCM; resample to 16 kHz mono and push to mixer. */
static bool rs_feed(resampler_t *rs, const int16_t *pcm, int samples, int channels, int hz)
{
    if (samples <= 0 || channels < 1 || channels > 2 || hz < 8000 || hz > 48000) {
        return true;
    }
    for (int i = 0; i < samples; i++) {
        int32_t v = (channels == 2) ? (((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2) : pcm[i];
        if (rs->mono_len >= rs->mono_cap) {
            /* should not happen with a 4096-sample buffer; drop to stay safe */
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

/* ---------------------------------------------------------------- worker */

static void music_task(void *arg)
{
    (void)arg;
    char *query = (char *)heap_caps_malloc(sizeof(s_query), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (query == NULL) {
        set_state(TG_MUSIC_ERROR);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    copy_utf8(query, sizeof(s_query), s_query);

    song_t *songs = (song_t *)heap_caps_calloc(MUSIC_LIMIT, sizeof(song_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
    if (st != NULL) {
        st->fd = -1;
    }

    if (songs == NULL || st == NULL || dec == NULL || in == NULL || pcm == NULL ||
        rs.mono == NULL || rs.out == NULL) {
        ESP_LOGE(TAG, "music: out of memory");
        set_state(TG_MUSIC_ERROR);
        goto cleanup;
    }
    mp3dec_init(dec);

    int count = search_songs(query, songs, MUSIC_LIMIT);
    if (count <= 0) {
        set_state(TG_MUSIC_ERROR);
        goto cleanup;
    }

    bool opened = false;
    unsigned long chosen_id = 0;
    char title[96] = "";
    char artist[48] = "";
    for (int i = 0; i < count && i < MUSIC_MAX_TRY && !s_stop; i++) {
        if (s_paused || s_asr) {
            i--;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        ESP_LOGI(TAG, "try %d/%d: %s - %s", i + 1, count < MUSIC_MAX_TRY ? count : MUSIC_MAX_TRY,
                 songs[i].name, songs[i].artist);
        if (open_stream(songs[i].id, st)) {
            copy_utf8(title, sizeof(title), songs[i].name);
            copy_utf8(artist, sizeof(artist), songs[i].artist);
            chosen_id = songs[i].id;
            opened = true;
            break;
        }
        ESP_LOGI(TAG, "skip unplayable id=%lu", songs[i].id);
    }
    if (!opened || s_stop) {
        ESP_LOGW(TAG, "music: no playable result for '%s'", query);
        set_state(s_stop ? TG_MUSIC_STOPPED : TG_MUSIC_ERROR);
        goto cleanup;
    }

    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(100));
    }
    copy_utf8(s_title, sizeof(s_title), title);
    copy_utf8(s_artist, sizeof(s_artist), artist);
    s_state = TG_MUSIC_PLAYING;
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
    ESP_LOGI(TAG, "playing: %s - %s (id=%lu, len=%ld)", title, artist,
             chosen_id, (long)st->content_len);

    int in_len = 0;
    bool eof = false;
    int frames = 0;
    int64_t bytes = 0;
    while (!s_stop) {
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
        while (in_len > 0 && !s_stop) {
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
                if (!rs_feed(&rs, pcm, samples, info.channels, info.hz)) {
                    break;
                }
            }
            if (in_len < 2048) {
                break;
            }
        }
        if (s_stop) {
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
            /* no MPEG sync in a full buffer: drop half to resynchronise */
            memmove(in, in + 2048, (size_t)(in_len - 2048));
            in_len -= 2048;
        }
    }
    if (!s_stop) {
        rs_flush(&rs);
    }
    ESP_LOGI(TAG, "music end: frames=%d bytes=%d stop=%d", frames, (int)bytes, (int)s_stop);
    http_close(st);
    if (s_stop) {
        tg_audio_music_set_stopped(1);
    }
    set_state(TG_MUSIC_STOPPED);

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
        ESP_LOGI(TAG, "music init (minimp3, netease http search)");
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
    s_paused = false;
    s_title[0] = 0;
    s_artist[0] = 0;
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
    while ((esp_timer_get_time() - t0) < 20000000LL) {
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
    } else if (strcmp(action, "stop") == 0) {
        s_stop = true;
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
