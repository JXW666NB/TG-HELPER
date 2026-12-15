/*
 * TGOS N1 - the LAN gateway for TGOS devices (classic ESP32 + 128x64 OLED).
 *
 * Two roles live in this firmware:
 *
 *   device role   - N1 is itself a TGOS device for the PC: it announces itself on UDP 9999, answers the join
 *                   handshake, accepts a permanent key on http://<n1>:1225/bind and re-joins on every boot using
 *                   the stored key fingerprint.
 *
 *   gateway role  - N1 owns every child device (lamp, sensors...): it scans for unbound TGOS devices, adopts them
 *                   (join + bind with a key that only N1 keeps), stores name/ip/key in NVS and exposes a small API
 *                   so the PC only ever talks to the N1:
 *
 *                     GET  /gateway/devices              list children with online state
 *                     POST /gateway/adopt  {"ip":...}     join + bind the device at that address
 *                     POST /gateway/route  {"name":...,"cmd":"brightness=80"}  forward a command by name
 *                     GET  /gateway/state?name=...        proxy the child's /state
 *                     POST /gateway/remove {"name":...}   forget a child
 *
 * The PC keeps one binding (the N1) and never stores child IPs, ports or keys.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_sntp.h"
#include "mbedtls/sha256.h"
#include "driver/gpio.h"
#include "cJSON.h"

#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"

#include "ssd1306.h"
#include "n1_ui.h"

static const char *TAG = "n1";

#define DISCOVER_PORT 9999
#define BIND_PORT     1225
#define N1_NAME       "网关N1"
#define N1_KIND       "gateway"
#define N1_FW         "N1-0.5.2"

#define MAX_CHILDREN   8
#define CHILD_NAME     32
#define CHILD_IP       16
#define CHILD_KEY      80

/* Generic JSON devices migrated from TGH (non-TGOS): TGH's device JSON table
 * is handed to N1; N1 stores it and sends messages per protocol. */
#define MAX_JSON_DEVS  8
#define JSON_CFG_MAX   1024

#define ANNOUNCE_UNBOUND_MS 2000
#define ANNOUNCE_BOUND_MS   5000
#define PAIR_WINDOW_MS      120000
#define ACCEPT_WINDOW_MS    60000

/* Panel pins:
 *  - classic ESP32 devkit: fixed SDA=21 / SCL=22
 *  - ESP32-C3 / ESP32-S3 Super Mini: -1 => n1_ui auto-detects common I2C pin pairs
 *    (GPIO8/9 first, then 5/6, 6/7, 4/5, ...); wire the OLED to any detected pair. */
#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32S3)
#define OLED_SDA (-1)
#define OLED_SCL (-1)
#else
#define OLED_SDA 21
#define OLED_SCL 22
#endif
#define OLED_ADDR 0x3C

/* ------------------------------------------------------------------ 状态 */

static volatile int s_status;         /* 0 no creds, 1 connecting, 2 connected */
static char s_ip[16] = "0.0.0.0";
static SemaphoreHandle_t s_lock;

static bool s_bound;                  /* PC bound to the N1 itself */
static char s_key[CHILD_KEY];
static char s_key_id[20];
static char s_pc[64];
static char s_pc_url[96];            /* PC bridge base URL (e.g. http://192.168.137.1:5001) */
static char s_pc_key[80];            /* PC bridge API key (may be empty) */
static volatile int64_t s_pair_until_us;
static volatile int64_t s_accept_until_us;
static volatile bool s_accepted;

typedef struct {
    char name[CHILD_NAME];
    char kind[16];
    char ip[CHILD_IP];
    char key[CHILD_KEY];
    bool online;
} child_t;

static child_t s_children[MAX_CHILDREN];
static int s_child_count;

typedef struct {
    bool used;
    char name[CHILD_NAME];
    char cfg[JSON_CFG_MAX];          /* canonical device JSON (name/device_type/protocol/params/on/off/presets) */
} json_dev_t;

static json_dev_t s_json_devs[MAX_JSON_DEVS];
static int s_json_count;

/* Wi-Fi SSID + weather cache (shown on the OLED UI, filled by weather_task). */
static char s_ssid[33];
static bool s_wx_ok;
static char s_wx_cond[24];
static char s_wx_temp[8];
static char s_wx_hum[8];
static char s_wx_wind[12];

/* ------------------------------------------------------------------ 工具 */

static bool nvs_read(const char *ns, const char *key, char *out, size_t len)
{
    nvs_handle_t h;
    out[0] = 0;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t n = len;
    esp_err_t err = nvs_get_blob(h, key, out, &n);
    nvs_close(h);
    if (err != ESP_OK || n == 0) {
        return false;
    }
    if (n > len - 1) {
        n = len - 1;
    }
    out[n] = 0;
    return true;
}

static bool nvs_write(const char *ns, const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_blob(h, key, val, strlen(val));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

static void nvs_erase(const char *ns, const char *key)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_erase_key(h, key);
    nvs_commit(h);
    nvs_close(h);
}

static void key_id_of(const char *key, char *out, size_t out_len)
{
    unsigned char digest[32];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const unsigned char *)key, strlen(key));
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    static const char hex[] = "0123456789abcdef";
    size_t n = (out_len - 1) / 2;
    if (n > 16) {
        n = 16;
    }
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0xF];
    }
    out[n * 2] = 0;
}

static void snapshot_ip(char *out, size_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(out, len, "%s", s_ip);
    xSemaphoreGive(s_lock);
}

static const char *json_get(const char *json, const char *key, char *out, size_t len)
{
    out[0] = 0;
    const char *p = strstr(json, key);
    if (p == NULL) {
        return NULL;
    }
    p = strchr(p, ':');
    if (p == NULL) {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '"') {
        p++;
    }
    size_t i = 0;
    while (p[i] && p[i] != '"' && p[i] != ',' && p[i] != '}' && i < len - 1) {
        out[i] = p[i];
        i++;
    }
    out[i] = 0;
    return out;
}

static bool http_get_json(const char *host, int port, const char *path, char *out, size_t out_len, int timeout_s);
static bool http_post_json(const char *host, int port, const char *path, const char *body, char *out, size_t out_len);

/* ------------------------------------------------------------ 儿童设备存储 */

static void children_save(void)
{
    char blob[1024];
    size_t off = 0;
    blob[0] = 0;
    for (int i = 0; i < s_child_count; i++) {
        off += snprintf(blob + off, sizeof(blob) - off, "%s|%s|%s|%s\n",
                        s_children[i].name, s_children[i].kind, s_children[i].ip, s_children[i].key);
        if (off >= sizeof(blob) - 128) {
            break;
        }
    }
    nvs_write("tgos_hub", "children", blob);
}

static void children_load(void)
{
    char blob[1024];
    s_child_count = 0;
    if (!nvs_read("tgos_hub", "children", blob, sizeof(blob))) {
        return;
    }
    char *line = strtok(blob, "\n");
    while (line != NULL && s_child_count < MAX_CHILDREN) {
        child_t *c = &s_children[s_child_count];
        char *p1 = strchr(line, '|');
        if (p1 == NULL) {
            break;
        }
        *p1 = 0;
        snprintf(c->name, sizeof(c->name), "%s", line);
        char *p2 = strchr(p1 + 1, '|');
        if (p2 == NULL) {
            break;
        }
        *p2 = 0;
        snprintf(c->kind, sizeof(c->kind), "%s", p1 + 1);
        char *p3 = strchr(p2 + 1, '|');
        if (p3 == NULL) {
            break;
        }
        *p3 = 0;
        snprintf(c->ip, sizeof(c->ip), "%s", p2 + 1);
        snprintf(c->key, sizeof(c->key), "%s", p3 + 1);
        c->online = false;
        s_child_count++;
        line = strtok(NULL, "\n");
    }
    ESP_LOGI(TAG, "children loaded: %d", s_child_count);
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 就地 URL 解码：/gateway/state?name=%E5%8F%B0%E7%81%AFL2 */
static void url_decode(char *s)
{
    char *d = s;
    for (; *s; s++) {
        if (*s == '%' && s[1] && s[2]) {
            int hi = hex_val(s[1]), lo = hex_val(s[2]);
            if (hi >= 0 && lo >= 0) {
                *d++ = (char)((hi << 4) | lo);
                s += 2;
                continue;
            }
        } else if (*s == '+') {
            *d++ = ' ';
            continue;
        }
        *d++ = *s;
    }
    *d = 0;
}

static child_t *child_find(const char *name)
{
    for (int i = 0; i < s_child_count; i++) {
        if (strcmp(s_children[i].name, name) == 0) {
            return &s_children[i];
        }
    }
    return NULL;
}

static void child_add(const char *name, const char *kind, const char *ip, const char *key)
{
    child_t *existing = child_find(name);
    if (existing != NULL) {
        snprintf(existing->ip, sizeof(existing->ip), "%s", ip);
        snprintf(existing->key, sizeof(existing->key), "%s", key);
        children_save();
        return;
    }
    if (s_child_count >= MAX_CHILDREN) {
        ESP_LOGW(TAG, "children full (%d), cannot add %s", MAX_CHILDREN, name);
        return;
    }
    child_t *c = &s_children[s_child_count++];
    snprintf(c->name, sizeof(c->name), "%s", name);
    snprintf(c->kind, sizeof(c->kind), "%s", kind);
    snprintf(c->ip, sizeof(c->ip), "%s", ip);
    snprintf(c->key, sizeof(c->key), "%s", key);
    c->online = true;
    children_save();
    ESP_LOGI(TAG, "child added: %s (%s) at %s", name, kind, ip);
}

/* ---------------------------------------------------------------- Wi-Fi */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    if (id == WIFI_EVENT_STA_START) {
        s_status = 1;
        esp_wifi_connect();
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        s_status = 1;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(s_ip, sizeof(s_ip), "0.0.0.0");
        xSemaphoreGive(s_lock);
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_wifi_connect();
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        xSemaphoreGive(s_lock);
        s_status = 2;
        ESP_LOGI(TAG, "connected, ip %s", s_ip);
        setenv("TZ", "CST-8", 1);
        tzset();
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "ntp.aliyun.com");
        esp_sntp_setservername(1, "cn.pool.ntp.org");
        esp_sntp_init();
    }
}

/* ------------------------------------------------------- HTTP 客户端（极简） */

static int tcp_connect(const char *host, int port)
{
    /* Resolve hostnames too (weather uses wttr.in; device targets are IP literals). */
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || res == NULL) {
        return -1;
    }
    struct sockaddr_in dst;
    memcpy(&dst, res->ai_addr, sizeof(dst));
    freeaddrinfo(res);
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return -1;
    }
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(sock, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
        close(sock);
        return -1;
    }
    return sock;
}

static bool http_call(const char *host, int port, const char *method, const char *path,
                      const char *body, char *out, size_t out_len)
{
    int sock = tcp_connect(host, port);
    if (sock < 0) {
        return false;
    }
    char req[1280];
    int n;
    if (body != NULL) {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.0\r\nHost: %s:%d\r\nContent-Type: application/json\r\n"
                     "Content-Length: %u\r\nConnection: close\r\n\r\n%s",
                     method, path, host, port, (unsigned)strlen(body), body);
    } else {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", method, path, host, port);
    }
    if (send(sock, req, (size_t)n, 0) != n) {
        close(sock);
        return false;
    }
    if (out == NULL || out_len == 0) {
        close(sock);
        return true;
    }
    size_t off = 0;
    out[0] = 0;
    while (off < out_len - 1) {
        int r = recv(sock, out + off, (int)(out_len - 1 - off), 0);
        if (r <= 0) {
            break;
        }
        off += (size_t)r;
    }
    out[off] = 0;
    close(sock);
    /* strip headers */
    char *body_start = strstr(out, "\r\n\r\n");
    if (body_start != NULL) {
        memmove(out, body_start + 4, strlen(body_start + 4) + 1);
    }
    return true;
}

static bool http_get_json(const char *host, int port, const char *path, char *out, size_t out_len, int timeout_s)
{
    (void)timeout_s;
    return http_call(host, port, "GET", path, NULL, out, out_len);
}

static bool http_post_json(const char *host, int port, const char *path, const char *body, char *out, size_t out_len)
{
    return http_call(host, port, "POST", path, body, out, out_len);
}

/* ------------------------------------------------------- 天气（wttr.in，纯 HTTP） */

/* 只保留可显示的 ASCII；大写；压缩空格；最多保留 maxchars 个字符。 */
static void wx_sanitize_upper(char *dst, size_t dn, const char *src, int maxchars)
{
    if (dn == 0) {
        return;
    }
    size_t o = 0;
    int chars = 0;
    bool last_space = false;
    for (const unsigned char *p = (const unsigned char *)src; *p && chars < maxchars; p++) {
        if (*p >= 0x80) {
            continue;
        }
        char c = (char)*p;
        if (c == '\r' || c == '\n' || c == '\t') {
            c = ' ';
        }
        if (c < 0x20 || c > 0x7E) {
            continue;
        }
        if (c == ' ') {
            if (o == 0 || last_space) {
                continue;
            }
            last_space = true;
        } else {
            last_space = false;
            if (c >= 'a' && c <= 'z') {
                c = (char)(c - 'a' + 'A');
            }
        }
        if (o + 1 < dn) {
            dst[o++] = c;
            chars++;
        }
    }
    while (o > 0 && dst[o - 1] == ' ') {
        o--;
    }
    dst[o] = 0;
}

/* 解析 wttr.in `/?format=%C|%t|%h|%w` 的响应：
 *   Overcast|-1°C|35%|↘8km/h  ->  cond=OVERCAST temp=-1 hum=35% wind=8KM/H */
static bool weather_parse(char *body, char *cond, size_t cn, char *temp, size_t tn,
                          char *hum, size_t hn, char *wind, size_t wn)
{
    if (body == NULL || cond == NULL || temp == NULL || hum == NULL || wind == NULL) {
        return false;
    }
    cond[0] = temp[0] = hum[0] = wind[0] = 0;
    size_t len = strlen(body);
    while (len > 0 && (body[len - 1] == '\n' || body[len - 1] == '\r' || body[len - 1] == ' ')) {
        body[--len] = 0;
    }
    char *f[4] = {body, NULL, NULL, NULL};
    int nf = 1;
    for (char *p = body; *p && nf < 4; p++) {
        if (*p == '|') {
            *p = 0;
            f[nf++] = p + 1;
        }
    }
    if (nf < 4) {
        return false;
    }
    wx_sanitize_upper(cond, cn, f[0], 20);

    const char *t = f[1];
    while (*t && !((*t >= '0' && *t <= '9') || *t == '-' || *t == '+')) {
        t++;
    }
    size_t ti = 0;
    if ((*t == '-' || *t == '+') && tn > 1) {
        if (*t == '-') {
            temp[ti++] = '-';
        }
        t++;
    }
    while (*t >= '0' && *t <= '9' && ti < tn - 1) {
        temp[ti++] = *t++;
    }
    temp[ti] = 0;

    const char *h = f[2];
    while (*h && !(*h >= '0' && *h <= '9')) {
        h++;
    }
    size_t hi = 0;
    while (*h >= '0' && *h <= '9' && hi < hn - 2) {
        hum[hi++] = *h++;
    }
    if (hi > 0) {
        hum[hi++] = '%';
    }
    hum[hi] = 0;

    const char *w = f[3];
    while (*w && !(*w >= '0' && *w <= '9')) {
        w++;
    }
    size_t wi = 0;
    while (*w >= '0' && *w <= '9' && wi < wn - 6) {
        wind[wi++] = *w++;
    }
    if (wi > 0) {
        snprintf(wind + wi, wn - wi, "KM/H");
    }

    if (cond[0] == 0) snprintf(cond, cn, "N/A");
    if (temp[0] == 0) snprintf(temp, tn, "N/A");
    if (hum[0] == 0) snprintf(hum, hn, "N/A");
    if (wind[0] == 0) snprintf(wind, wn, "N/A");
    return true;
}

static void weather_task(void *arg)
{
    (void)arg;
    while (s_status < 2) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    vTaskDelay(pdMS_TO_TICKS(2500));
    while (true) {
        char buf[384];
        bool ok = http_call("wttr.in", 80, "GET", "/?format=%C|%t|%h|%w", NULL, buf, sizeof(buf));
        if (ok) {
            char cond[24], temp[8], hum[8], wind[12];
            if (weather_parse(buf, cond, sizeof(cond), temp, sizeof(temp),
                              hum, sizeof(hum), wind, sizeof(wind))) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_wx_ok = true;
                snprintf(s_wx_cond, sizeof(s_wx_cond), "%s", cond);
                snprintf(s_wx_temp, sizeof(s_wx_temp), "%s", temp);
                snprintf(s_wx_hum, sizeof(s_wx_hum), "%s", hum);
                snprintf(s_wx_wind, sizeof(s_wx_wind), "%s", wind);
                xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "weather: %s %s %s %s", cond, temp, hum, wind);
                vTaskDelay(pdMS_TO_TICKS(10 * 60 * 1000));
                continue;
            }
        }
        ESP_LOGW(TAG, "weather fetch failed, retry in 60s");
        vTaskDelay(pdMS_TO_TICKS(60 * 1000));
    }
}

/* ------------------------------------------------------- 网关动作（adopt/route） */

static bool child_join_bind(const char *ip, const char *name_hint, char *out_name, size_t name_len, char *out_kind, size_t kind_len)
{
    char ipbuf[24];
    snprintf(ipbuf, sizeof(ipbuf), "%s", ip);
    /* 1) join: ask the device for its real address */
    char ack[512];
    char join[160];
    snprintf(join, sizeof(join), "{\"tg_join\":1,\"pc\":\"%s\",\"nonce\":\"n1\"}", N1_NAME);
    char real_ip[40];
    char real_port[40];
    snprintf(real_ip, sizeof(real_ip), "%s", ipbuf);
    snprintf(real_port, sizeof(real_port), "%d", BIND_PORT);
    char name[CHILD_NAME] = "";
    char kind[16] = "lamp";
    {
        int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock >= 0) {
            struct sockaddr_in to;
            memset(&to, 0, sizeof(to));
            to.sin_family = AF_INET;
            to.sin_port = htons(DISCOVER_PORT);
            to.sin_addr.s_addr = inet_addr(ipbuf);
            sendto(sock, join, strlen(join), 0, (struct sockaddr *)&to, sizeof(to));
            struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int r = recvfrom(sock, ack, sizeof(ack) - 1, 0, (struct sockaddr *)&from, &fl);
            close(sock);
            if (r > 0) {
                ack[r] = 0;
                char tmp[32];
                if (json_get(ack, "\"ip\"", tmp, sizeof(tmp)) != NULL) {
                    snprintf(real_ip, sizeof(real_ip), "%s", tmp);
                }
                if (json_get(ack, "\"port\"", tmp, sizeof(tmp)) != NULL) {
                    snprintf(real_port, sizeof(real_port), "%s", tmp);
                }
                if (json_get(ack, "\"name\"", name, sizeof(name)) == NULL) {
                    name[0] = 0;
                }
                if (json_get(ack, "\"kind\"", kind, sizeof(kind)) == NULL) {
                    kind[0] = 0;
                }
            } else {
                ESP_LOGW(TAG, "adopt %s: no join answer", ipbuf);
            }
        }
    }
    if (name[0] == 0) {
        snprintf(name, sizeof(name), "%s", name_hint && name_hint[0] ? name_hint : ipbuf);
    }
    if (kind[0] == 0) {
        snprintf(kind, sizeof(kind), "lamp");
    }
    /* 2) bind with the key N1 generates and keeps */
    char key[CHILD_KEY];
    for (int i = 0; i < 32; i++) {
        snprintf(key + i * 2, 3, "%02x", (unsigned)(esp_random() & 0xFF));
    }
    key[64] = 0;
    char body[256];
    snprintf(body, sizeof(body), "{\"key\":\"%s\",\"pc\":\"%s\"}", key, N1_NAME);
    char resp[256];
    int port = atoi(real_port);
    if (!http_post_json(real_ip, port, "/bind", body, resp, sizeof(resp))) {
        ESP_LOGW(TAG, "adopt %s: bind failed", real_ip);
        return false;
    }
    child_add(name, kind, real_ip, key);
    snprintf(out_name, name_len, "%s", name);
    snprintf(out_kind, kind_len, "%s", kind);
    return true;
}

static bool child_route(const char *name, const char *cmd, char *out, size_t out_len)
{
    child_t *c = child_find(name);
    if (c == NULL) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"unknown device\"}");
        return false;
    }
    char path[256];
    char enc[160];
    size_t j = 0;
    for (size_t i = 0; cmd[i] && j < sizeof(enc) - 4; i++) {
        unsigned char ch = (unsigned char)cmd[i];
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            ch == '=' || ch == ',' || ch == '.' || ch == '-' || ch == '_') {
            enc[j++] = (char)ch;
        } else {
            j += (size_t)snprintf(enc + j, sizeof(enc) - j, "%%%02X", ch);
        }
    }
    enc[j] = 0;
    snprintf(path, sizeof(path), "/cmd?cmd=%s", enc);
    if (!http_get_json(c->ip, 80, path, out, out_len, 3)) {
        c->online = false;
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"device unreachable\"}");
        return false;
    }
    c->online = true;
    return true;
}

static void child_check_online(void)
{
    for (int i = 0; i < s_child_count; i++) {
        char buf[256];
        s_children[i].online = http_get_json(s_children[i].ip, 80, "/id", buf, sizeof(buf), 2);
    }
}

/* ------------------------------------------- 通用 JSON 设备（TGH 迁入的非 TGOS 设备） */

static const char *jstr(const cJSON *o, const char *key)
{
    if (o == NULL || !cJSON_IsObject(o)) {
        return "";
    }
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}

static int jint(const cJSON *o, const char *key, int def)
{
    if (o == NULL || !cJSON_IsObject(o)) {
        return def;
    }
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(it) ? it->valueint : def;
}

static void json_devs_save(void)
{
    for (int i = 0; i < MAX_JSON_DEVS; i++) {
        char key[8];
        snprintf(key, sizeof(key), "jd%d", i);
        if (i < s_json_count && s_json_devs[i].used && s_json_devs[i].cfg[0]) {
            nvs_write("tgos_hub", key, s_json_devs[i].cfg);
        } else {
            nvs_erase("tgos_hub", key);
        }
    }
}

static void json_devs_load(void)
{
    s_json_count = 0;
    memset(s_json_devs, 0, sizeof(s_json_devs));
    for (int i = 0; i < MAX_JSON_DEVS; i++) {
        char key[8];
        char buf[JSON_CFG_MAX];
        snprintf(key, sizeof(key), "jd%d", i);
        if (!nvs_read("tgos_hub", key, buf, sizeof(buf))) {
            break;
        }
        if (buf[0] == 0) {
            continue;
        }
        cJSON *o = cJSON_Parse(buf);
        if (o == NULL) {
            continue;
        }
        const char *nm = jstr(o, "name");
        if (nm[0] && s_json_count < MAX_JSON_DEVS) {
            json_dev_t *d = &s_json_devs[s_json_count++];
            d->used = true;
            snprintf(d->name, sizeof(d->name), "%s", nm);
            snprintf(d->cfg, sizeof(d->cfg), "%s", buf);
        }
        cJSON_Delete(o);
    }
    ESP_LOGI(TAG, "json devices loaded: %d", s_json_count);
}

static int json_dev_find(const char *name)
{
    for (int i = 0; i < s_json_count; i++) {
        if (s_json_devs[i].used && strcmp(s_json_devs[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

/* profile for TGH sync_home: {device_type, on_msg, off_msg, controls:[{name,cmd}...]} */
static void profile_from_cfg(const cJSON *cfg, cJSON *out)
{
    const char *dt = jstr(cfg, "device_type");
    cJSON_AddStringToObject(out, "device_type", dt[0] ? dt : "complex");
    const char *on = jstr(cfg, "on_msg");
    cJSON_AddStringToObject(out, "on_msg", on[0] ? on : "ON");
    const char *off = jstr(cfg, "off_msg");
    cJSON_AddStringToObject(out, "off_msg", off[0] ? off : "OFF");
    cJSON *ctrls = cJSON_AddArrayToObject(out, "controls");
    const cJSON *presets = cJSON_GetObjectItemCaseSensitive(cfg, "presets");
    const cJSON *p;
    cJSON_ArrayForEach(p, presets) {
        const char *pn = jstr(p, "name");
        const char *pm = jstr(p, "msg");
        if (pm[0] == 0) {
            continue;
        }
        cJSON *c = cJSON_CreateObject();
        cJSON_AddStringToObject(c, "name", pn[0] ? pn : pm);
        cJSON_AddStringToObject(c, "cmd", pm);
        cJSON_AddItemToArray(ctrls, c);
    }
}

/* 与 TGH 同规则：bool on/off→on_msg/off_msg；complex 预设名→msg；否则原样；避免重复映射时误改。 */
static void json_effective_cmd(const cJSON *cfg, const char *cmd, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s", cmd);
    const char *dt = jstr(cfg, "device_type");
    if (strcmp(dt, "bool") == 0) {
        const char *on = jstr(cfg, "on_msg");
        const char *off = jstr(cfg, "off_msg");
        if (strcmp(cmd, "on") == 0) {
            snprintf(out, out_len, "%s", on[0] ? on : "ON");
        } else if (strcmp(cmd, "off") == 0) {
            snprintf(out, out_len, "%s", off[0] ? off : "OFF");
        }
        return;
    }
    const cJSON *presets = cJSON_GetObjectItemCaseSensitive(cfg, "presets");
    const cJSON *p;
    cJSON_ArrayForEach(p, presets) {
        if (strcmp(jstr(p, "name"), cmd) == 0) {
            const char *m = jstr(p, "msg");
            if (m[0]) {
                snprintf(out, out_len, "%s", m);
            }
            break;
        }
    }
}

static bool send_udp_raw(const char *host, int port, const char *msg, char *out, size_t out_len)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || res == NULL) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"udp resolve failed\"}");
        return false;
    }
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        freeaddrinfo(res);
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"udp socket failed\"}");
        return false;
    }
    int n = (int)strlen(msg);
    int sent = (int)sendto(sock, msg, (size_t)n, 0, res->ai_addr, res->ai_addrlen);
    close(sock);
    freeaddrinfo(res);
    if (sent != n) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"udp send failed\"}");
        return false;
    }
    snprintf(out, out_len, "{\"ok\":1,\"via\":\"n1\",\"protocol\":\"udp\",\"sent\":%d}", sent);
    return true;
}

static bool send_tcp_raw(const char *host, int port, const char *msg, char *out, size_t out_len)
{
    int sock = tcp_connect(host, port);
    if (sock < 0) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"tcp connect failed\"}");
        return false;
    }
    int n = (int)strlen(msg);
    int sent = (int)send(sock, msg, (size_t)n, 0);
    close(sock);
    if (sent != n) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"tcp send failed\"}");
        return false;
    }
    snprintf(out, out_len, "{\"ok\":1,\"via\":\"n1\",\"protocol\":\"tcp\",\"sent\":%d}", sent);
    return true;
}

/* 电脑代发：N1 保存配置/归属，但 serial（COM 口在电脑）与 mqtt（TGH 常配 localhost broker）
 * 这类 N1 无法直接触达的协议，由 N1 回调 TGH 的 /api/internal/gateway/execute 执行。 */
static bool json_send_pc_bridge(const cJSON *cfg, const char *name, const char *msg, char *out, size_t out_len)
{
    if (s_pc_url[0] == 0) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"pc bridge not configured\"}");
        return false;
    }
    char host[64];
    int port = 5001;
    const char *p = s_pc_url;
    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    }
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    if (colon != NULL && (slash == NULL || colon < slash)) {
        size_t n = (size_t)(colon - p);
        if (n >= sizeof(host)) n = sizeof(host) - 1;
        memcpy(host, p, n);
        host[n] = 0;
        port = atoi(colon + 1);
    } else {
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        if (n >= sizeof(host)) n = sizeof(host) - 1;
        memcpy(host, p, n);
        host[n] = 0;
    }
    if (host[0] == 0) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"pc bridge url invalid\"}");
        return false;
    }
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "key", s_pc_key);
    cJSON *dev = cJSON_AddObjectToObject(body, "device");
    cJSON_AddStringToObject(dev, "name", name);
    cJSON_AddStringToObject(dev, "protocol", jstr(cfg, "protocol"));
    const cJSON *par = cJSON_GetObjectItemCaseSensitive(cfg, "params");
    cJSON_AddItemToObject(dev, "params", cJSON_IsObject(par) ? cJSON_Duplicate(par, 1) : cJSON_CreateObject());
    cJSON_AddStringToObject(body, "msg", msg);
    char *req = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (req == NULL) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"pc bridge encode failed\"}");
        return false;
    }
    char resp[768];
    bool ok = http_post_json(host, port, "/api/internal/gateway/execute", req, resp, sizeof(resp));
    cJSON_free(req);
    if (!ok) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"pc bridge unreachable\"}");
        return false;
    }
    cJSON *r = cJSON_Parse(resp);
    if (r == NULL) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"pc bridge bad response\"}");
        return false;
    }
    cJSON *okj = cJSON_GetObjectItemCaseSensitive(r, "ok");
    bool good = cJSON_IsTrue(okj) || (cJSON_IsNumber(okj) && okj->valueint == 1);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "ok", good ? 1 : 0);
    cJSON_AddStringToObject(o, "via", "pc");
    if (good) {
        cJSON_AddStringToObject(o, "result", jstr(r, "result"));
    } else {
        const char *err = jstr(r, "error");
        if (err[0] == 0) err = jstr(r, "result");
        cJSON_AddStringToObject(o, "error", err[0] ? err : "pc execute failed");
    }
    char *t = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    cJSON_Delete(r);
    if (t != NULL) {
        snprintf(out, out_len, "%s", t);
        cJSON_free(t);
    } else {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"pc bridge reply encode failed\"}");
    }
    return good;
}

static bool json_device_route(const char *name, const char *cmd, char *out, size_t out_len)
{
    int idx = json_dev_find(name);
    if (idx < 0) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"unknown device\"}");
        return false;
    }
    cJSON *cfg = cJSON_Parse(s_json_devs[idx].cfg);
    if (cfg == NULL) {
        snprintf(out, out_len, "{\"ok\":0,\"error\":\"bad device config\"}");
        return false;
    }
    char msg[256];
    json_effective_cmd(cfg, cmd, msg, sizeof(msg));
    const char *proto = jstr(cfg, "protocol");
    const cJSON *par = cJSON_GetObjectItemCaseSensitive(cfg, "params");
    bool ok = false;
    if (strcmp(proto, "udp") == 0) {
        const char *ip = jstr(par, "ip");
        int port = jint(par, "port", 0);
        if (ip[0] == 0 || port <= 0 || port > 65535) {
            snprintf(out, out_len, "{\"ok\":0,\"error\":\"bad udp target\"}");
        } else {
            ok = send_udp_raw(ip, port, msg, out, out_len);
        }
    } else if (strcmp(proto, "tcp") == 0) {
        const char *ip = jstr(par, "ip");
        int port = jint(par, "port", 0);
        if (ip[0] == 0 || port <= 0 || port > 65535) {
            snprintf(out, out_len, "{\"ok\":0,\"error\":\"bad tcp target\"}");
        } else {
            ok = send_tcp_raw(ip, port, msg, out, out_len);
        }
    } else {
        ok = json_send_pc_bridge(cfg, name, msg, out, out_len);
    }
    cJSON_Delete(cfg);
    return ok;
}

/* --------------------------------------------------------------- 广播/入职 */

static void announce_once(int sock)
{
    char ip[16];
    snapshot_ip(ip, sizeof(ip));
    if (strcmp(ip, "0.0.0.0") == 0) {
        return;
    }
    char buf[320];
    int n = snprintf(buf, sizeof(buf),
                     "{\"tgos\":1,\"kind\":\"%s\",\"name\":\"%s\",\"port\":%d,\"fw\":\"%s\",\"ip\":\"%s\","
                     "\"caps\":[\"hub\",\"display\"],\"bound\":%d,\"key_id\":\"%s\",\"children\":%d}",
                     N1_KIND, N1_NAME, BIND_PORT, N1_FW, ip, s_bound ? 1 : 0,
                     s_bound ? s_key_id : "", s_child_count);
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(DISCOVER_PORT);
    struct sockaddr_in mask;
    memset(&mask, 0, sizeof(mask));
    /* broadcast on the station subnet: 255.255.255.255 is enough on a simple LAN; keep it simple */
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(sock, buf, (size_t)n, 0, (struct sockaddr *)&to, sizeof(to));
}

static void handle_packet(const char *pkt, const char *from_ip, int sock, struct sockaddr_in *from)
{
    if (strncmp(pkt, "TGH-DISCOVER", 12) == 0 || strncmp(pkt, "TGOS-DISCOVER", 13) == 0) {
        char reply[320];
        char ip[16];
        snapshot_ip(ip, sizeof(ip));
        int n = snprintf(reply, sizeof(reply),
                         "{\"tgos\":1,\"kind\":\"%s\",\"name\":\"%s\",\"port\":%d,\"ip\":\"%s\",\"fw\":\"%s\","
                         "\"bound\":%d,\"key_id\":\"%s\",\"children\":%d}",
                         N1_KIND, N1_NAME, BIND_PORT, ip, N1_FW, s_bound ? 1 : 0,
                         s_bound ? s_key_id : "", s_child_count);
        sendto(sock, reply, (size_t)n, 0, (struct sockaddr *)from, sizeof(*from));
        return;
    }
    if (strstr(pkt, "\"tg_join\"") != NULL) {
        char nonce[32] = "";
        json_get(pkt, "\"nonce\"", nonce, sizeof(nonce));
        char pc[64] = "";
        if (json_get(pkt, "\"pc\"", pc, sizeof(pc)) != NULL && pc[0]) {
            snprintf(s_pc, sizeof(s_pc), "%s", pc);
        }
        s_pair_until_us = esp_timer_get_time() + (int64_t)PAIR_WINDOW_MS * 1000;
        char ip[16];
        snapshot_ip(ip, sizeof(ip));
        char reply[256];
        int n = snprintf(reply, sizeof(reply),
                         "{\"tg_join_ack\":1,\"ip\":\"%s\",\"port\":%d,\"name\":\"%s\",\"kind\":\"%s\",\"nonce\":\"%s\"}",
                         ip, BIND_PORT, N1_NAME, N1_KIND, nonce);
        sendto(sock, reply, (size_t)n, 0, (struct sockaddr *)from, sizeof(*from));
        ESP_LOGI(TAG, "join from %s (%s)", from_ip, s_pc);
        return;
    }
    if (strstr(pkt, "\"tg_accept\"") != NULL) {
        s_accepted = true;
        ESP_LOGI(TAG, "accepted by %s, going quiet", from_ip);
    }

    /* 子设备开机对暗号：子设备公告里带 kind/key_id；与 N1 保存的子设备密钥指纹匹配就回
     * tg_accept，子设备随后安静下来，N1 记在线。 */
    if (strstr(pkt, "\"kind\"") != NULL && strstr(pkt, "\"key_id\"") != NULL &&
        strstr(pkt, "\"tg_join\"") == NULL && strstr(pkt, "\"tg_accept\"") == NULL) {
        char name[CHILD_NAME] = "";
        char key_id[24] = "";
        json_get(pkt, "\"name\"", name, sizeof(name));
        json_get(pkt, "\"key_id\"", key_id, sizeof(key_id));
        child_t *c = name[0] ? child_find(name) : NULL;
        if (c != NULL && key_id[0]) {
            char expect[20] = "";
            key_id_of(c->key, expect, sizeof(expect));
            if (strcmp(expect, key_id) == 0) {
                char reply[128];
                int n = snprintf(reply, sizeof(reply),
                                 "{\"tg_accept\":1,\"pc\":\"%s\",\"key_id\":\"%s\"}", N1_NAME, key_id);
                sendto(sock, reply, (size_t)n, 0, (struct sockaddr *)from, sizeof(*from));
                c->online = true;
                if (strcmp(c->ip, from_ip) != 0) {
                    /* 子设备 DHCP 换 IP：密钥指纹匹配后跟随公告地址，避免继续向旧 IP 发指令/探测 */
                    ESP_LOGI(TAG, "child %s ip updated: %s -> %s", name, c->ip, from_ip);
                    snprintf(c->ip, sizeof(c->ip), "%s", from_ip);
                    children_save();
                }
                ESP_LOGI(TAG, "child %s accepted (%s)", name, from_ip);
            }
        }
    }
}

static void discovery_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        vTaskDelete(NULL);
        return;
    }
    int on = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in me;
    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons(DISCOVER_PORT);
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&me, sizeof(me)) != 0) {
        ESP_LOGE(TAG, "discovery bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 150000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI(TAG, "gateway up: udp/%d announce as %s", DISCOVER_PORT, N1_NAME);
    s_accept_until_us = esp_timer_get_time() + (int64_t)ACCEPT_WINDOW_MS * 1000;
    int64_t last = 0;
    while (true) {
        char pkt[512];
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(sock, pkt, sizeof(pkt) - 1, 0, (struct sockaddr *)&from, &fl);
        if (n > 0) {
            pkt[n] = 0;
            char from_ip[16];
            snprintf(from_ip, sizeof(from_ip), "%s", inet_ntoa(from.sin_addr));
            handle_packet(pkt, from_ip, sock, &from);
        }
        const int64_t now = esp_timer_get_time();
        const bool pairing = now < s_pair_until_us;
        const bool quiet = s_bound && s_accepted;
        if (!pairing && !quiet) {
            const int period = s_bound ? ANNOUNCE_BOUND_MS : ANNOUNCE_UNBOUND_MS;
            if (now - last > (int64_t)period * 1000) {
                last = now;
                announce_once(sock);
            }
        }
    }
}

/* -------------------------------------------------------------- 绑定服务 */

static esp_err_t bind_info(httpd_req_t *req)
{
    char ip[16];
    snapshot_ip(ip, sizeof(ip));
    char buf[260];
    int n = snprintf(buf, sizeof(buf),
                     "{\"name\":\"%s\",\"kind\":\"%s\",\"fw\":\"%s\",\"ip\":\"%s\",\"port\":%d,"
                     "\"bound\":%d,\"key_id\":\"%s\",\"children\":%d}",
                     N1_NAME, N1_KIND, N1_FW, ip, BIND_PORT, s_bound ? 1 : 0, s_bound ? s_key_id : "", s_child_count);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t bind_post(httpd_req_t *req)
{
    char body[384];
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "no body");
    }
    body[len] = 0;
    char key[CHILD_KEY];
    if (json_get(body, "\"key\"", key, sizeof(key)) == NULL || strlen(key) < 16) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad key");
    }
    snprintf(s_key, sizeof(s_key), "%s", key);
    key_id_of(s_key, s_key_id, sizeof(s_key_id));
    s_bound = true;
    s_accepted = true;
    nvs_write("tgos_lan", "key", s_key);
    nvs_write("tgos_lan", "key_id", s_key_id);
    nvs_write("tgos_lan", "bound", "1");
    char pc[64] = "";
    if (json_get(body, "\"pc\"", pc, sizeof(pc)) != NULL && pc[0]) {
        snprintf(s_pc, sizeof(s_pc), "%s", pc);
        nvs_write("tgos_lan", "pc", s_pc);
    }
    char pc_url[96] = "";
    if (json_get(body, "\"pc_url\"", pc_url, sizeof(pc_url)) != NULL && pc_url[0]) {
        snprintf(s_pc_url, sizeof(s_pc_url), "%s", pc_url);
        nvs_write("tgos_lan", "pc_url", s_pc_url);
    }
    char pc_key[80] = "";
    if (json_get(body, "\"pc_key\"", pc_key, sizeof(pc_key)) != NULL && pc_key[0]) {
        snprintf(s_pc_key, sizeof(s_pc_key), "%s", pc_key);
        nvs_write("tgos_lan", "pc_key", s_pc_key);
    }
    ESP_LOGI(TAG, "bound by '%s', key_id %s", s_pc, s_key_id);
    char buf[160];
    int n = snprintf(buf, sizeof(buf), "{\"ok\":1,\"bound\":1,\"key_id\":\"%s\",\"name\":\"%s\"}", s_key_id, N1_NAME);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t unbind_post(httpd_req_t *req)
{
    s_bound = false;
    s_accepted = false;
    s_key[0] = 0;
    s_key_id[0] = 0;
    nvs_write("tgos_lan", "bound", "0");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":1,\"bound\":0}");
}

static void start_bind_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    const httpd_config_t defaults = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.server_port = BIND_PORT;
    cfg.ctrl_port = defaults.ctrl_port + 1;
    cfg.lru_purge_enable = true;
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "bind server failed");
        return;
    }
    static const httpd_uri_t u_info = { .uri = "/info", .method = HTTP_GET, .handler = bind_info };
    static const httpd_uri_t u_bind = { .uri = "/bind", .method = HTTP_POST, .handler = bind_post };
    static const httpd_uri_t u_unbind = { .uri = "/unbind", .method = HTTP_POST, .handler = unbind_post };
    httpd_register_uri_handler(srv, &u_info);
    httpd_register_uri_handler(srv, &u_bind);
    httpd_register_uri_handler(srv, &u_unbind);
    ESP_LOGI(TAG, "bind server on :%d", BIND_PORT);
}

/* -------------------------------------------------------------- 网关接口 */

static esp_err_t gw_devices(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_sendstr(req, "{\"ok\":0}");
    }
    cJSON_AddNumberToObject(root, "ok", 1);
    cJSON *arr = cJSON_AddArrayToObject(root, "devices");
    for (int i = 0; i < s_child_count; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", s_children[i].name);
        cJSON_AddStringToObject(o, "kind", s_children[i].kind);
        cJSON_AddStringToObject(o, "ip", s_children[i].ip);
        cJSON_AddBoolToObject(o, "online", s_children[i].online);
        cJSON_AddStringToObject(o, "key_id", "");
        cJSON_AddItemToArray(arr, o);
    }
    for (int i = 0; i < s_json_count; i++) {
        if (!s_json_devs[i].used) {
            continue;
        }
        cJSON *cfg = cJSON_Parse(s_json_devs[i].cfg);
        if (cfg == NULL) {
            continue;
        }
        const char *proto = jstr(cfg, "protocol");
        const cJSON *par = cJSON_GetObjectItemCaseSensitive(cfg, "params");
        const char *ip = jstr(par, "ip");
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", s_json_devs[i].name);
        cJSON_AddStringToObject(o, "kind", proto);
        cJSON_AddStringToObject(o, "ip", ip);
        cJSON_AddBoolToObject(o, "generic", true);
        cJSON_AddStringToObject(o, "protocol", proto);
        cJSON *prof = cJSON_AddObjectToObject(o, "profile");
        if (prof != NULL) {
            profile_from_cfg(cfg, prof);
        }
        cJSON_AddItemToArray(arr, o);
        cJSON_Delete(cfg);
    }
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (txt == NULL) {
        return httpd_resp_sendstr(req, "{\"ok\":0}");
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, txt);
    cJSON_free(txt);
    return err;
}

static char *recv_body(httpd_req_t *req, char *buf, size_t len)
{
    int r = httpd_req_recv(req, buf, len - 1);
    if (r <= 0) {
        return NULL;
    }
    buf[r] = 0;
    return buf;
}

static esp_err_t gw_adopt(httpd_req_t *req)
{
    char body[256];
    if (recv_body(req, body, sizeof(body)) == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "no body");
    }
    char ip[16];
    if (json_get(body, "\"ip\"", ip, sizeof(ip)) == NULL || ip[0] == 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "no ip");
    }
    char name_hint[CHILD_NAME] = "";
    json_get(body, "\"name\"", name_hint, sizeof(name_hint));
    char name[CHILD_NAME];
    char kind[16];
    if (!child_join_bind(ip, name_hint, name, sizeof(name), kind, sizeof(kind))) {
        httpd_resp_set_status(req, "502 Bad Gateway");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"adopt failed\"}");
    }
    char out[192];
    int n = snprintf(out, sizeof(out), "{\"ok\":1,\"name\":\"%s\",\"kind\":\"%s\",\"ip\":\"%s\"}", name, kind, ip);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, n);
}

/* 把 TGH 的非 TGOS 设备 JSON 表接收并保存到 N1（真正迁移；TGH 之后删除本地设备）。 */
static esp_err_t gw_register(httpd_req_t *req)
{
    char body[2048];
    if (recv_body(req, body, sizeof(body)) == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "no body");
    }
    cJSON *in = cJSON_Parse(body);
    if (in == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"bad json\"}");
    }
    const char *name = jstr(in, "name");
    const char *proto = jstr(in, "protocol");
    if (name[0] == 0 || proto[0] == 0) {
        cJSON_Delete(in);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"need name and protocol\"}");
    }
    if (child_find(name) != NULL) {
        cJSON_Delete(in);
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"name already used by a tgos child\"}");
    }
    const cJSON *par = cJSON_GetObjectItemCaseSensitive(in, "params");
    if (strcmp(proto, "udp") == 0 || strcmp(proto, "tcp") == 0) {
        const char *ip = jstr(par, "ip");
        int port = jint(par, "port", 0);
        if (ip[0] == 0 || port <= 0 || port > 65535) {
            cJSON_Delete(in);
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"udp/tcp need params.ip and params.port\"}");
        }
    }
    cJSON *cfg = cJSON_CreateObject();
    cJSON_AddStringToObject(cfg, "name", name);
    const char *dt = jstr(in, "device_type");
    cJSON_AddStringToObject(cfg, "device_type", dt[0] ? dt : "complex");
    cJSON_AddStringToObject(cfg, "protocol", proto);
    cJSON_AddItemToObject(cfg, "params", cJSON_IsObject(par) ? cJSON_Duplicate(par, 1) : cJSON_CreateObject());
    const char *on = jstr(in, "on_msg");
    cJSON_AddStringToObject(cfg, "on_msg", on[0] ? on : "ON");
    const char *off = jstr(in, "off_msg");
    cJSON_AddStringToObject(cfg, "off_msg", off[0] ? off : "OFF");
    const cJSON *presets = cJSON_GetObjectItemCaseSensitive(in, "presets");
    cJSON_AddItemToObject(cfg, "presets", cJSON_IsArray(presets) ? cJSON_Duplicate(presets, 1) : cJSON_CreateArray());
    char *cfgtxt = cJSON_PrintUnformatted(cfg);
    cJSON_Delete(cfg);
    char pc_url[96] = "";
    json_get(body, "\"pc_url\"", pc_url, sizeof(pc_url));
    char pc_key[80] = "";
    json_get(body, "\"pc_key\"", pc_key, sizeof(pc_key));
    if (pc_url[0]) {
        snprintf(s_pc_url, sizeof(s_pc_url), "%s", pc_url);
        nvs_write("tgos_lan", "pc_url", s_pc_url);
    }
    if (pc_url[0] || pc_key[0]) {
        snprintf(s_pc_key, sizeof(s_pc_key), "%s", pc_key);
        nvs_write("tgos_lan", "pc_key", s_pc_key);
    }
    if (cfgtxt == NULL || strlen(cfgtxt) >= JSON_CFG_MAX) {
        if (cfgtxt != NULL) {
            cJSON_free(cfgtxt);
        }
        cJSON_Delete(in);
        httpd_resp_set_status(req, "413 Payload Too Large");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"config too large\"}");
    }
    int idx = json_dev_find(name);
    if (idx < 0) {
        if (s_json_count >= MAX_JSON_DEVS) {
            cJSON_free(cfgtxt);
            cJSON_Delete(in);
            httpd_resp_set_status(req, "507 Insufficient Storage");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"json device slots full\"}");
        }
        idx = s_json_count++;
    }
    s_json_devs[idx].used = true;
    snprintf(s_json_devs[idx].name, sizeof(s_json_devs[idx].name), "%s", name);
    snprintf(s_json_devs[idx].cfg, sizeof(s_json_devs[idx].cfg), "%s", cfgtxt);
    cJSON_free(cfgtxt);
    json_devs_save();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddNumberToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "name", name);
    char *txt = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    cJSON_Delete(in);
    if (txt == NULL) {
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"encode failed\"}");
    }
    ESP_LOGI(TAG, "registered json device: %s (%s), %d total json", name, proto, s_json_count);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, txt);
    cJSON_free(txt);
    return err;
}

static esp_err_t gw_route(httpd_req_t *req)
{
    char body[768];
    if (recv_body(req, body, sizeof(body)) == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "no body");
    }
    char name[CHILD_NAME];
    char cmd[256];
    if (json_get(body, "\"name\"", name, sizeof(name)) == NULL ||
        json_get(body, "\"cmd\"", cmd, sizeof(cmd)) == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "need name and cmd");
    }
    char out[768];
    bool ok;
    if (child_find(name) != NULL) {
        ok = child_route(name, cmd, out, sizeof(out));
    } else {
        ok = json_device_route(name, cmd, out, sizeof(out));
    }
    httpd_resp_set_status(req, ok ? "200 OK" : "502 Bad Gateway");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, strlen(out));
}

static esp_err_t gw_state(httpd_req_t *req)
{
    char query[128];
    char name[CHILD_NAME] = "";
    char out[256] = "{\"ok\":0,\"error\":\"need name\"}";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "name", name, sizeof(name)) == ESP_OK) {
            url_decode(name);
        }
    }
    child_t *c = child_find(name);
    if (c != NULL) {
        if (http_get_json(c->ip, 80, "/state", out, sizeof(out), 3)) {
            c->online = true;
        } else {
            c->online = false;
            snprintf(out, sizeof(out), "{\"ok\":0,\"error\":\"device unreachable\"}");
        }
    } else if (json_dev_find(name) >= 0) {
        snprintf(out, sizeof(out), "{\"ok\":0,\"error\":\"no state for json device\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, strlen(out));
}

static esp_err_t gw_remove(httpd_req_t *req)
{
    char body[256];
    if (recv_body(req, body, sizeof(body)) == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "no body");
    }
    char name[CHILD_NAME];
    if (json_get(body, "\"name\"", name, sizeof(name)) == NULL) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "need name");
    }
    for (int i = 0; i < s_child_count; i++) {
        if (strcmp(s_children[i].name, name) == 0) {
            /* 真正解绑：让子设备清掉密钥并恢复广播（失败也照样从网关注册表移除） */
            if (s_children[i].online) {
                char resp[128];
                http_post_json(s_children[i].ip, BIND_PORT, "/unbind", "{}", resp, sizeof(resp));
            } else {
                ESP_LOGW(TAG, "remove %s: offline, skip unbind", name);
            }
            for (int j = i; j < s_child_count - 1; j++) {
                s_children[j] = s_children[j + 1];
            }
            s_child_count--;
            children_save();
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"ok\":1,\"generic\":false}");
        }
    }
    int idx = json_dev_find(name);
    if (idx >= 0) {
        cJSON *cfg = cJSON_Parse(s_json_devs[idx].cfg);
        if (cfg == NULL) {
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"bad stored config\"}");
        }
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddNumberToObject(resp, "ok", 1);
        cJSON_AddBoolToObject(resp, "generic", true);
        cJSON_AddStringToObject(resp, "name", name);
        cJSON_AddItemToObject(resp, "config", cfg);
        char *txt = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        for (int j = idx; j < s_json_count - 1; j++) {
            s_json_devs[j] = s_json_devs[j + 1];
        }
        s_json_count--;
        memset(&s_json_devs[s_json_count], 0, sizeof(json_dev_t));
        json_devs_save();
        ESP_LOGI(TAG, "removed json device: %s, %d left", name, s_json_count);
        if (txt == NULL) {
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"encode failed\"}");
        }
        httpd_resp_set_type(req, "application/json");
        esp_err_t err = httpd_resp_sendstr(req, txt);
        cJSON_free(txt);
        return err;
    }
    {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":1,\"generic\":false}");
    }
}

static esp_err_t gw_id(httpd_req_t *req)
{
    char ip[16];
    snapshot_ip(ip, sizeof(ip));
    char buf[220];
    int n = snprintf(buf, sizeof(buf),
                     "{\"name\":\"%s\",\"kind\":\"%s\",\"fw\":\"%s\",\"ip\":\"%s\",\"port\":%d,"
                     "\"bound\":%d,\"key_id\":\"%s\",\"children\":%d,\"json_children\":%d}",
                     N1_NAME, N1_KIND, N1_FW, ip, BIND_PORT, s_bound ? 1 : 0, s_bound ? s_key_id : "",
                     s_child_count + s_json_count, s_json_count);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static void start_gateway_http(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    /* /gateway/adopt 内嵌 join+bind 的 HTTP 客户端（约 2KB 缓冲区），默认 httpd 栈
     * (4KB) 会栈溢出并复位；给足 10KB。 */
    cfg.stack_size = 12288;
    cfg.lru_purge_enable = true;
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "gateway http failed");
        return;
    }
    static const httpd_uri_t u_id = { .uri = "/id", .method = HTTP_GET, .handler = gw_id };
    static const httpd_uri_t u_devs = { .uri = "/gateway/devices", .method = HTTP_GET, .handler = gw_devices };
    static const httpd_uri_t u_adopt = { .uri = "/gateway/adopt", .method = HTTP_POST, .handler = gw_adopt };
    static const httpd_uri_t u_route = { .uri = "/gateway/route", .method = HTTP_POST, .handler = gw_route };
    static const httpd_uri_t u_state = { .uri = "/gateway/state", .method = HTTP_GET, .handler = gw_state };
    static const httpd_uri_t u_remove = { .uri = "/gateway/remove", .method = HTTP_POST, .handler = gw_remove };
    static const httpd_uri_t u_register = { .uri = "/gateway/register", .method = HTTP_POST, .handler = gw_register };
    httpd_register_uri_handler(srv, &u_id);
    httpd_register_uri_handler(srv, &u_devs);
    httpd_register_uri_handler(srv, &u_adopt);
    httpd_register_uri_handler(srv, &u_route);
    httpd_register_uri_handler(srv, &u_state);
    httpd_register_uri_handler(srv, &u_remove);
    httpd_register_uri_handler(srv, &u_register);
    ESP_LOGI(TAG, "gateway http on :80 (/gateway/devices /adopt /route /state /remove /register)");
}

/* ------------------------------------------------------------------ OLED UI 状态快照 */

void n1_ui_snapshot(n1_ui_state_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->wifi_status = s_status;
    snprintf(out->ssid, sizeof(out->ssid), "%s", s_ssid);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(out->ip, sizeof(out->ip), "%s", s_ip);
    out->bound = s_bound;
    out->children_count = s_child_count + s_json_count;
    int online = 0;
    for (int i = 0; i < s_child_count; i++) {
        if (s_children[i].online) {
            online++;
        }
    }
    int n = 0;
    for (int i = 0; i < s_child_count && n < N1_UI_MAX_CHILDREN; i++) {
        n1_ui_child_t *dst = &out->children[n++];
        snprintf(dst->name, sizeof(dst->name), "%s", s_children[i].name);
        snprintf(dst->kind, sizeof(dst->kind), "%s", s_children[i].kind);
        dst->online = s_children[i].online;
        dst->generic = false;
        dst->proto[0] = 0;
    }
    /* 迁移到 N1 的通用 JSON 设备也列在 OLED 设备页（无在线探测；右侧显示传输协议） */
    for (int i = 0; i < s_json_count && n < N1_UI_MAX_CHILDREN; i++) {
        if (!s_json_devs[i].used) {
            continue;
        }
        n1_ui_child_t *dst = &out->children[n++];
        snprintf(dst->name, sizeof(dst->name), "%s", s_json_devs[i].name);
        char proto[12] = "";
        json_get(s_json_devs[i].cfg, "\"protocol\"", proto, sizeof(proto));
        snprintf(dst->kind, sizeof(dst->kind), "%s", proto[0] ? proto : "json");
        snprintf(dst->proto, sizeof(dst->proto), "%s", proto);
        dst->online = false;
        dst->generic = true;
    }
    out->children_online = online;
    out->weather_ok = s_wx_ok;
    snprintf(out->weather_cond, sizeof(out->weather_cond), "%s", s_wx_cond);
    snprintf(out->weather_temp, sizeof(out->weather_temp), "%s", s_wx_temp);
    snprintf(out->weather_hum, sizeof(out->weather_hum), "%s", s_wx_hum);
    snprintf(out->weather_wind, sizeof(out->weather_wind), "%s", s_wx_wind);
    xSemaphoreGive(s_lock);
    if (s_status >= 2) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            out->rssi = ap.rssi;
        }
    }
}

/* ------------------------------------------------------------------ main */

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    s_lock = xSemaphoreCreateMutex();
    children_load();
    json_devs_load();
    char v[8];
    s_bound = nvs_read("tgos_lan", "bound", v, sizeof(v)) && v[0] == '1';
    if (s_bound) {
        nvs_read("tgos_lan", "key", s_key, sizeof(s_key));
        nvs_read("tgos_lan", "key_id", s_key_id, sizeof(s_key_id));
        nvs_read("tgos_lan", "pc", s_pc, sizeof(s_pc));
        nvs_read("tgos_lan", "pc_url", s_pc_url, sizeof(s_pc_url));
        nvs_read("tgos_lan", "pc_key", s_pc_key, sizeof(s_pc_key));
        if (s_key_id[0] == 0 && s_key[0]) {
            key_id_of(s_key, s_key_id, sizeof(s_key_id));
        }
    }
    ESP_LOGI(TAG, "TGOS N1 %s, %s, %d children, %d json devices", N1_FW, s_bound ? "bound" : "unbound",
             s_child_count, s_json_count);

    char ssid[33], pass[65];
    if (!nvs_read("tgos_lan", "ssid", ssid, sizeof(ssid))) {
        ESP_LOGW(TAG, "no wifi credentials in NVS namespace tgos_lan (ssid/pass)");
        return;
    }
    snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
    nvs_read("tgos_lan", "pass", pass, sizeof(pass));

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&init);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL, NULL);
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    size_t n = strlen(ssid);
    if (n > sizeof(wc.sta.ssid)) n = sizeof(wc.sta.ssid);
    memcpy(wc.sta.ssid, ssid, n);
    n = strlen(pass);
    if (n > sizeof(wc.sta.password)) n = sizeof(wc.sta.password);
    memcpy(wc.sta.password, pass, n);
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_start();

    start_gateway_http();
    start_bind_server();
    xTaskCreate(discovery_task, "n1_disc", 5120, NULL, 4, NULL);
    xTaskCreate(weather_task, "n1_wx", 4608, NULL, 1, NULL);
    n1_ui_start(OLED_SDA, OLED_SCL, OLED_ADDR);
}
