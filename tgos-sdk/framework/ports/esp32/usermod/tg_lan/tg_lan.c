/*
 * tg_lan - native Wi-Fi, discovery, onboarding and control for TGOS devices without a hosted co-processor.
 *
 * The glasses reach the network through the ESP32-C5 over SDIO (esp_hosted); the lamp and the gateway are plain
 * ESP32-S3 chips and use the on-chip Wi-Fi. This module owns everything the device needs to live in the TG Home
 * ecosystem:
 *
 *   onboarding (UDP 9999)
 *     - the device broadcasts its identity to 255.255.255.255 AND its subnet broadcast
 *       (e.g. 192.168.137.255, ip|~netmask) every 2 s while unbound
 *     - the PC answers with {"tg_join":1,...}; the device replies with its real address and port 1225 and stops
 *       broadcasting for a pairing window
 *     - the PC then posts the permanent key to http://<device>:1225/bind
 *   afterwards (boot handshake)
 *     - the device broadcasts once with its key fingerprint ("key_id") and waits for {"tg_accept":1}; a matching
 *       fingerprint means TG Home/N1 already knows it, and the device goes quiet until the next boot
 *   control (TCP 80): GET /id, /state, /cmd
 *   bind (TCP 1225): GET /info, POST /bind, POST /unbind
 *
 * Storage: NVS namespace "tgos_lan" (ssid/pass/bound/key/key_id/pc). MicroPython owns the FAT partition through its
 * own driver, so a plain fopen() from C never sees a file there; NVS is the storage both sides share.
 *
 * Part of TGOS (MicroPython usermod).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "tg_l2_ai.h"
#include "tg_l2_music.h"
#include "esp_heap_caps.h"
void tg_ai_wake_request(void);
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_sntp.h"
#include "mbedtls/sha256.h"

#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "tg_lan.h"
#include "cJSON.h"

static const char *TAG = "tg_lan";

#define TG_LAN_DISCOVER_PORT 9999
#define TG_LAN_BIND_PORT     1225
#define TG_LAN_NAME          "台灯L2"
#define TG_LAN_KIND          "lamp"
#define TG_LAN_FW            "L2-0.6.0"

/* 配对/发现/绑定响应里主动上报的"设备自述"：设备类型 + 控制项（按钮名 + 实际指令）。
 * TG Home 收到后会在设备面板里自动创建同名设备，按钮完全按这里面来；
 * 以后台灯增加功能，只需改这一处，TGH 端不用改代码。 */
#define TG_LAN_PROFILE_JSON \
    "{\"device_type\":\"complex\",\"controls\":[" \
    "{\"name\":\"开灯\",\"cmd\":\"on\"}," \
    "{\"name\":\"关灯\",\"cmd\":\"off\"}," \
    "{\"name\":\"亮度 80%\",\"cmd\":\"brightness=80\"}," \
    "{\"name\":\"亮度 40%\",\"cmd\":\"brightness=40\"}," \
    "{\"name\":\"抬头\",\"cmd\":\"angle=60\"}," \
    "{\"name\":\"低头\",\"cmd\":\"angle=180\"}," \
    "{\"name\":\"暖光\",\"cmd\":\"color=warm\"}," \
    "{\"name\":\"冷光\",\"cmd\":\"color=cool\"}]}"
#define TG_LAN_NVS_NS        "tgos_lan"

#define ANNOUNCE_UNBOUND_MS  2000
#define ANNOUNCE_BOUND_MS    5000
#define ANNOUNCE_ACCEPTED_MS 15000   /* 已绑定/已确认后仍低频公告，方便全网段被动发现 */
#define PAIR_WINDOW_MS       120000
#define ACCEPT_WINDOW_MS     60000

static volatile int s_status;          /* 0 unconfigured, 1 connecting, 2 connected */
static char s_ip[16] = "0.0.0.0";
static SemaphoreHandle_t s_ip_lock;

/* Binding state */
static bool s_bound;
static char s_key[80];
static char s_key_id[20];              /* first 16 hex chars of sha256(key) */
static char s_pc[64];
static char s_pc_url[128];   /* 电脑桥接地址（TGH 绑定/发现时下发），传话工具用 */
static char s_pc_key[96];    /* 电脑桥接 API key（bridge_api_key） */
static volatile int64_t s_pair_until_us;    /* announce pause after a join */
static volatile int64_t s_accept_until_us;  /* bound: wait for tg_accept until this */
static volatile bool s_accepted;

/* ------------------------------------------------------------------ config */

static bool nvs_read_str(const char *key, char *out, size_t out_len)
{
    nvs_handle_t h;
    if (nvs_open(TG_LAN_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = out_len;
    esp_err_t err = nvs_get_blob(h, key, out, &len);
    nvs_close(h);
    if (err != ESP_OK || len == 0) {
        return false;
    }
    if (len > out_len - 1) {
        len = out_len - 1;
    }
    out[len] = 0;
    return out[0] != 0;
}

static bool nvs_write_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(TG_LAN_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_blob(h, key, val, strlen(val));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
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
    const char hex[] = "0123456789abcdef";
    size_t n = (out_len - 1) / 2;
    for (size_t i = 0; i < n && i < 16; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0xF];
    }
    out[n * 2 < out_len ? n * 2 : out_len - 1] = 0;
    if (n * 2 >= out_len) {
        out[out_len - 1] = 0;
    }
}

static bool config_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    pass[0] = 0;
    if (!nvs_read_str("ssid", ssid, ssid_len)) {
        return false;
    }
    nvs_read_str("pass", pass, pass_len);
    return true;
}

static void binding_load(void)
{
    char v[8];
    s_bound = nvs_read_str("bound", v, sizeof(v)) && v[0] == '1';
    s_key[0] = 0;
    s_key_id[0] = 0;
    s_pc[0] = 0;
    if (s_bound) {
        nvs_read_str("key", s_key, sizeof(s_key));
        nvs_read_str("key_id", s_key_id, sizeof(s_key_id));
        nvs_read_str("pc", s_pc, sizeof(s_pc));
        if (s_key_id[0] == 0 && s_key[0] != 0) {
            key_id_of(s_key, s_key_id, sizeof(s_key_id));
        }
    }
    ESP_LOGI(TAG, "binding: %s%s%s", s_bound ? "bound" : "unbound",
             s_bound ? ", key_id " : "", s_bound ? s_key_id : "");
}

/* 电脑桥接地址与密钥：TGH 绑定（/bind）或自动发现后写入 NVS，传话工具 pc_delegate 使用。 */
static void pc_link_load(void)
{
    s_pc_url[0] = 0;
    s_pc_key[0] = 0;
    nvs_read_str("pc_url", s_pc_url, sizeof(s_pc_url));
    nvs_read_str("pc_key", s_pc_key, sizeof(s_pc_key));
    if (s_pc_url[0] != 0) {
        ESP_LOGI(TAG, "pc link config: url=%s key=%s", s_pc_url, s_pc_key[0] ? "present" : "none");
    }
}

const char *tg_lan_pc_url(void)
{
    return s_pc_url;
}

const char *tg_lan_pc_key(void)
{
    return s_pc_key;
}

/* ------------------------------------------------------------------- events */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    if (id == WIFI_EVENT_STA_START) {
        s_status = 1;
        esp_wifi_connect();
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        s_status = 1;
        xSemaphoreTake(s_ip_lock, portMAX_DELAY);
        snprintf(s_ip, sizeof(s_ip), "0.0.0.0");
        xSemaphoreGive(s_ip_lock);
        ESP_LOGW(TAG, "disconnected, retrying in 2 s");
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_wifi_connect();
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        xSemaphoreTake(s_ip_lock, portMAX_DELAY);
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        xSemaphoreGive(s_ip_lock);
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

/* -------------------------------------------------------------- onboarding */

static void snapshot_ip(char *out, size_t len)
{
    xSemaphoreTake(s_ip_lock, portMAX_DELAY);
    snprintf(out, len, "%s", s_ip);
    xSemaphoreGive(s_ip_lock);
}

/* 本网段定向广播地址（ip | ~netmask，如 192.168.137.255）。
 * 只发 255.255.255.255 时，部分 AP / 多网卡环境会把广播挡在默认网卡；
 * 同时发定向广播，同网段内都能收到。 */
static uint32_t subnet_broadcast(void)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == NULL) {
        return 0;
    }
    esp_netif_ip_info_t ipi;
    if (esp_netif_get_ip_info(netif, &ipi) != ESP_OK || ipi.ip.addr == 0 || ipi.netmask.addr == 0) {
        return 0;
    }
    return ipi.ip.addr | ~ipi.netmask.addr;
}

static void send_announce(int sock, const char *buf, int n, uint32_t addr)
{
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(TG_LAN_DISCOVER_PORT);
    to.sin_addr.s_addr = addr;
    sendto(sock, buf, (size_t)n, 0, (struct sockaddr *)&to, sizeof(to));
}

static void announce_once(int sock)
{
    char ip[16];
    snapshot_ip(ip, sizeof(ip));
    if (strcmp(ip, "0.0.0.0") == 0) {
        return;
    }
    char buf[768];
    int n = snprintf(buf, sizeof(buf),
                     "{\"tgos\":1,\"kind\":\"%s\",\"name\":\"%s\",\"port\":%d,\"fw\":\"%s\",\"ip\":\"%s\","
                     "\"caps\":[\"light\",\"servo\",\"mic\",\"display\"],\"bound\":%d,\"key_id\":\"%s\","
                     "\"profile\":%s}",
                     TG_LAN_KIND, TG_LAN_NAME, TG_LAN_BIND_PORT, TG_LAN_FW, ip, s_bound ? 1 : 0,
                     s_bound ? s_key_id : "", TG_LAN_PROFILE_JSON);
    /* 同时发全址广播和本网段定向广播（去重） */
    send_announce(sock, buf, n, htonl(INADDR_BROADCAST));
    const uint32_t bcast = subnet_broadcast();
    if (bcast != 0 && bcast != htonl(INADDR_BROADCAST)) {
        send_announce(sock, buf, n, bcast);
    }
    struct in_addr ba;
    ba.s_addr = bcast;
    ESP_LOGI(TAG, "announce -> 255.255.255.255 + %s (bound=%d accepted=%d)", inet_ntoa(ba), s_bound ? 1 : 0, s_accepted ? 1 : 0);
}

static void handle_join(const char *json, const char *from_ip, int sock, struct sockaddr_in *from)
{
    char nonce[32] = "";
    const char *p = strstr(json, "\"nonce\"");
    if (p != NULL) {
        p = strchr(p, ':');
        if (p != NULL) {
            p++;
            while (*p == ' ' || *p == '"') {
                p++;
            }
            size_t i = 0;
            while (p[i] && p[i] != '"' && i < sizeof(nonce) - 1) {
                nonce[i] = p[i];
                i++;
            }
            nonce[i] = 0;
        }
    }
    const char *pc = strstr(json, "\"pc\"");
    if (pc != NULL) {
        char name[64] = "";
        pc = strchr(pc, ':');
        if (pc != NULL) {
            pc++;
            while (*pc == ' ' || *pc == '"') {
                pc++;
            }
            size_t i = 0;
            while (pc[i] && pc[i] != '"' && i < sizeof(name) - 1) {
                name[i] = pc[i];
                i++;
            }
            name[i] = 0;
            if (name[0]) {
                snprintf(s_pc, sizeof(s_pc), "%s", name);
            }
        }
    }
    s_pair_until_us = esp_timer_get_time() + (int64_t)PAIR_WINDOW_MS * 1000;
    char ip[16];
    snapshot_ip(ip, sizeof(ip));
    char reply[768];
    int n = snprintf(reply, sizeof(reply),
                     "{\"tg_join_ack\":1,\"ip\":\"%s\",\"port\":%d,\"name\":\"%s\",\"kind\":\"%s\",\"nonce\":\"%s\","
                     "\"profile\":%s}",
                     ip, TG_LAN_BIND_PORT, TG_LAN_NAME, TG_LAN_KIND, nonce, TG_LAN_PROFILE_JSON);
    sendto(sock, reply, (size_t)n, 0, (struct sockaddr *)from, sizeof(*from));
    ESP_LOGI(TAG, "join from %s (%s), pairing window %d s, replied ip %s:%d",
             from_ip, s_pc, PAIR_WINDOW_MS / 1000, ip, TG_LAN_BIND_PORT);
}

static void discovery_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "discovery socket failed");
        vTaskDelete(NULL);
        return;
    }
    int broadcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in me;
    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons(TG_LAN_DISCOVER_PORT);
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&me, sizeof(me)) < 0) {
        ESP_LOGE(TAG, "discovery bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 150000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ESP_LOGI(TAG, "discovery on udp/%d as %s (%s)", TG_LAN_DISCOVER_PORT, TG_LAN_NAME,
             s_bound ? "bound, boot handshake" : "unbound, waiting for join");
    s_accept_until_us = esp_timer_get_time() + (int64_t)ACCEPT_WINDOW_MS * 1000;
    int64_t last_announce = 0;

    while (true) {
        char pkt[512];
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        int n = recvfrom(sock, pkt, sizeof(pkt) - 1, 0, (struct sockaddr *)&from, &fromlen);
        if (n > 0) {
            pkt[n] = 0;
            char from_ip[16];
            snprintf(from_ip, sizeof(from_ip), "%s", inet_ntoa(from.sin_addr));
            if (strncmp(pkt, "TGH-DISCOVER", 12) == 0 || strncmp(pkt, "TGOS-DISCOVER", 13) == 0) {
                char reply[768];
                char ip[16];
                snapshot_ip(ip, sizeof(ip));
                int len = snprintf(reply, sizeof(reply),
                                   "{\"tgos\":1,\"kind\":\"%s\",\"name\":\"%s\",\"port\":%d,\"ip\":\"%s\","
                                   "\"fw\":\"%s\",\"bound\":%d,\"key_id\":\"%s\",\"profile\":%s}",
                                   TG_LAN_KIND, TG_LAN_NAME, TG_LAN_BIND_PORT, ip, TG_LAN_FW,
                                   s_bound ? 1 : 0, s_bound ? s_key_id : "", TG_LAN_PROFILE_JSON);
                sendto(sock, reply, (size_t)len, 0, (struct sockaddr *)&from, fromlen);
                ESP_LOGD(TAG, "answered discovery from %s", from_ip);   /* 全网段扫描时每秒几百次，降为 debug */
            } else if (strstr(pkt, "\"tg_join\"") != NULL) {
                handle_join(pkt, from_ip, sock, &from);
            } else if (strstr(pkt, "\"tg_accept\"") != NULL) {
                s_accepted = true;
                ESP_LOGI(TAG, "accepted by TG Home (%s), going quiet", from_ip);
            }
        }

        const int64_t now = esp_timer_get_time();
        const bool pairing = now < s_pair_until_us;
        const bool waiting_accept = s_bound && !s_accepted && now < s_accept_until_us;
        if (!pairing) {
            int period = ANNOUNCE_UNBOUND_MS;
            if (s_bound) {
                /* 等待 accept 期间 5 秒一次；已确认后仍每 15 秒公告，保证同网段被动发现 */
                period = s_accepted ? ANNOUNCE_ACCEPTED_MS : ANNOUNCE_BOUND_MS;
            }
            if (now - last_announce > (int64_t)period * 1000) {
                last_announce = now;
                announce_once(sock);
            }
        }
        if (s_bound && s_accepted && !waiting_accept) {
            /* Nothing to do until the next boot; keep the socket open for TGH-DISCOVER queries. */
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
}

/* ------------------------------------------------------------- bind server */

static const char *json_find(const char *json, const char *key, char *out, size_t out_len)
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
    while (p[i] && p[i] != '"' && p[i] != ',' && p[i] != '}' && i < out_len - 1) {
        out[i] = p[i];
        i++;
    }
    out[i] = 0;
    return out;
}

static esp_err_t bind_info(httpd_req_t *req)
{
    char ip[16];
    snapshot_ip(ip, sizeof(ip));
    char buf[768];
    int n = snprintf(buf, sizeof(buf),
                     "{\"name\":\"%s\",\"kind\":\"%s\",\"fw\":\"%s\",\"ip\":\"%s\",\"port\":%d,"
                     "\"bound\":%d,\"key_id\":\"%s\",\"profile\":%s}",
                     TG_LAN_NAME, TG_LAN_KIND, TG_LAN_FW, ip, TG_LAN_BIND_PORT,
                     s_bound ? 1 : 0, s_bound ? s_key_id : "", TG_LAN_PROFILE_JSON);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t bind_post(httpd_req_t *req)
{
    char body[640];
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "no body");
    }
    body[len] = 0;
    char key[80];
    if (json_find(body, "\"key\"", key, sizeof(key)) == NULL || strlen(key) < 16) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad key");
    }
    char pc[64];
    if (json_find(body, "\"pc\"", pc, sizeof(pc)) == NULL) {
        pc[0] = 0;
    }
    /* TGH 绑定设备时顺带下发电脑桥接地址与密钥（设备传话用，参照眼镜的配对方式） */
    {
        char pc_url[128];
        if (json_find(body, "\"pc_url\"", pc_url, sizeof(pc_url)) != NULL && pc_url[0] != 0) {
            snprintf(s_pc_url, sizeof(s_pc_url), "%s", pc_url);
            nvs_write_str("pc_url", s_pc_url);
        }
        char pc_key[96];
        if (json_find(body, "\"pc_key\"", pc_key, sizeof(pc_key)) != NULL && pc_key[0] != 0) {
            snprintf(s_pc_key, sizeof(s_pc_key), "%s", pc_key);
            nvs_write_str("pc_key", s_pc_key);
        }
    }
    snprintf(s_key, sizeof(s_key), "%s", key);
    key_id_of(s_key, s_key_id, sizeof(s_key_id));
    s_bound = true;
    s_accepted = true;
    nvs_write_str("key", s_key);
    nvs_write_str("key_id", s_key_id);
    if (pc[0]) {
        snprintf(s_pc, sizeof(s_pc), "%s", pc);
        nvs_write_str("pc", s_pc);
    }
    nvs_write_str("bound", "1");
    ESP_LOGI(TAG, "bound: key_id %s, pc '%s'", s_key_id, s_pc);
    char buf[768];
    int n = snprintf(buf, sizeof(buf), "{\"ok\":1,\"bound\":1,\"key_id\":\"%s\",\"name\":\"%s\",\"profile\":%s}",
                     s_key_id, TG_LAN_NAME, TG_LAN_PROFILE_JSON);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t unbind_post(httpd_req_t *req)
{
    s_bound = false;
    s_accepted = false;
    s_key[0] = 0;
    s_key_id[0] = 0;
    s_pc[0] = 0;
    nvs_write_str("bound", "0");
    nvs_write_str("key", "");
    nvs_write_str("key_id", "");
    ESP_LOGI(TAG, "unbound by request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":1,\"bound\":0}");
}

static void start_bind_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = TG_LAN_BIND_PORT;
    cfg.lru_purge_enable = true;
    const httpd_config_t defaults = HTTPD_DEFAULT_CONFIG();
    cfg.ctrl_port = defaults.ctrl_port + 1;   /* the control socket must not clash with the :80 server */
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "bind server start failed on %d", TG_LAN_BIND_PORT);
        return;
    }
    const httpd_uri_t u_info = { .uri = "/info", .method = HTTP_GET, .handler = bind_info };
    const httpd_uri_t u_bind = { .uri = "/bind", .method = HTTP_POST, .handler = bind_post };
    const httpd_uri_t u_unbind = { .uri = "/unbind", .method = HTTP_POST, .handler = unbind_post };
    httpd_register_uri_handler(server, &u_info);
    httpd_register_uri_handler(server, &u_bind);
    httpd_register_uri_handler(server, &u_unbind);
    ESP_LOGI(TAG, "bind server on :%d (/info /bind /unbind)", TG_LAN_BIND_PORT);
}

/* --------------------------------------------------------------- http api */

static int s_power = 1;
static int s_brightness = 60;
static int s_angle = 0;
static char s_color[96] = "warm";

/* implemented by tg_l2_lamp.c on the lamp; absent on other boards */
extern void tg_lamp_apply(int power, int brightness, int angle, const char *color) __attribute__((weak));
extern int tg_lamp_get_angle(void) __attribute__((weak));
extern int tg_lamp_get_power(void) __attribute__((weak));
extern int tg_lamp_get_brightness(void) __attribute__((weak));

static esp_err_t http_id(httpd_req_t *req)
{
    char ip[16];
    snapshot_ip(ip, sizeof(ip));
    char buf[768];
    int n = snprintf(buf, sizeof(buf),
                     "{\"name\":\"%s\",\"kind\":\"%s\",\"fw\":\"%s\",\"ip\":\"%s\",\"port\":80,"
                     "\"bound\":%d,\"key_id\":\"%s\",\"profile\":%s}",
                     TG_LAN_NAME, TG_LAN_KIND, TG_LAN_FW, ip, s_bound ? 1 : 0, s_bound ? s_key_id : "",
                     TG_LAN_PROFILE_JSON);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static void lamp_sync_from_actuator(void)
{
    if (tg_lamp_get_angle != NULL) {
        s_angle = tg_lamp_get_angle();
        s_power = tg_lamp_get_power();
        s_brightness = tg_lamp_get_brightness();
    }
}

static esp_err_t http_state(httpd_req_t *req)
{
    lamp_sync_from_actuator();
    char buf[160];
    int n = snprintf(buf, sizeof(buf),
                     "{\"power\":%d,\"brightness\":%d,\"angle\":%d,\"color\":\"%s\",\"bound\":%d}",
                     s_power, s_brightness, s_angle, s_color, s_bound ? 1 : 0);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

/* 查询串是 URL 编码的（中文会变成 %E6%8A%8A...），先解回 UTF-8 文本再匹配命令。 */
static void tg_url_decode(char *s)
{
    char *w = s;
    for (char *r = s; *r != 0; r++) {
        if (*r == '+') {
            *w++ = ' ';
        } else if (*r == '%' && r[1] != 0 && r[2] != 0) {
            const int hi = r[1] >= '0' && r[1] <= '9' ? r[1] - '0'
                        : (r[1] >= 'a' && r[1] <= 'f' ? r[1] - 'a' + 10 : r[1] - 'A' + 10);
            const int lo = r[2] >= '0' && r[2] <= '9' ? r[2] - '0'
                        : (r[2] >= 'a' && r[2] <= 'f' ? r[2] - 'a' + 10 : r[2] - 'A' + 10);
            *w++ = (char)((hi << 4) | lo);
            r += 2;
        } else {
            *w++ = *r;
        }
    }
    *w = 0;
}

static esp_err_t http_wav(httpd_req_t *req)
{
    const int cap = 700 * 1024;   /* 20 秒 16k16bit 最多 640KB */
    uint8_t *buf = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    const int n = tg_l2_ai_last_wav(buf, cap);
    if (n <= 0) {
        heap_caps_free(buf);
        httpd_resp_set_status(req, "404 Not Found");
        return httpd_resp_sendstr(req, "no recording yet");
    }
    httpd_resp_set_type(req, "audio/wav");
    const esp_err_t err = httpd_resp_send(req, (const char *)buf, n);
    heap_caps_free(buf);
    return err;
}

static esp_err_t http_rec(httpd_req_t *req)
{
    char query[64];
    int sec = 5;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char v[16];
        if (httpd_query_key_value(query, "sec", v, sizeof(v)) == ESP_OK) {
            sec = atoi(v);
        }
    }
    tg_l2_ai_set_rec_seconds(sec);
    tg_l2_ai_record_async();
    return httpd_resp_sendstr(req, "recording");
}

static esp_err_t http_music(httpd_req_t *req)
{
    char title[96] = "";
    char artist[48] = "";
    char source[16] = "";
    char mode[16] = "";
    int st = TG_MUSIC_STOPPED;
    tg_l2_music_status(title, sizeof(title), artist, sizeof(artist), &st);
    tg_l2_music_source(source, sizeof(source));
    tg_l2_music_mode_name(tg_l2_music_mode_get(), mode, sizeof(mode));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddNumberToObject(o, "state", st);
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "artist", artist);
    cJSON_AddStringToObject(o, "source", source);
    cJSON_AddStringToObject(o, "mode", mode);
    char *out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, out ? out : "{}");
    if (out != NULL) {
        cJSON_free(out);
    }
    return err;
}

static void music_cmd_task(void *arg)
{
    char *q = (char *)arg;
    ESP_LOGI(TAG, "musicplay task: '%s'", q ? q : "");
    tg_l2_music_play(q);
    free(q);
    vTaskDelete(NULL);
}

static esp_err_t http_cmd(httpd_req_t *req)
{
    char query[384];
    char cmd[192] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "cmd", cmd, sizeof(cmd)) != ESP_OK) {
            cmd[0] = 0;
        }
    }
    if (cmd[0] == 0) {
        int len = httpd_req_recv(req, query, sizeof(query) - 1);
        if (len > 0) {
            query[len] = 0;
            char *p = strstr(query, "cmd=");
            if (p != NULL) {
                snprintf(cmd, sizeof(cmd), "%s", p + 4);
            }
        }
    }
    tg_url_decode(cmd);
    ESP_LOGI(TAG, "cmd '%s'", cmd);
    if (strcmp(cmd, "ai") == 0) {
        tg_ai_wake_request();
    } else if (strncmp(cmd, "aiask ", 6) == 0) {
        tg_l2_ai_ask_async(cmd + 6);
    } else if (strncmp(cmd, "musicplay ", 10) == 0) {
        char *q = strdup(cmd + 10);
        if (q != NULL) {
            if (xTaskCreate(music_cmd_task, "music_cmd", 4096, q, 4, NULL) != pdPASS) {
                ESP_LOGE(TAG, "music cmd task create failed");
                free(q);
            }
        }
    } else if (strcmp(cmd, "musicpause") == 0) {
        tg_l2_music_control("pause");
    } else if (strcmp(cmd, "musicresume") == 0) {
        tg_l2_music_control("resume");
    } else if (strcmp(cmd, "musictoggle") == 0) {
        tg_l2_music_toggle();
    } else if (strcmp(cmd, "musicstop") == 0) {
        tg_l2_music_control("stop");
    } else if (strcmp(cmd, "musicnext") == 0) {
        tg_l2_music_control("next");
    } else if (strcmp(cmd, "musicprev") == 0) {
        tg_l2_music_control("prev");
    } else if (strncmp(cmd, "musicmode ", 10) == 0) {
        tg_l2_music_mode_set(cmd + 10);
    } else if (strcmp(cmd, "on") == 0) {
        s_power = 1;
    } else if (strcmp(cmd, "off") == 0) {
        s_power = 0;
    } else if (strncmp(cmd, "brightness=", 11) == 0) {
        s_brightness = atoi(cmd + 11);
        if (s_brightness < 0) s_brightness = 0;
        if (s_brightness > 100) s_brightness = 100;
    } else if (strncmp(cmd, "angle=", 6) == 0) {
        s_angle = atoi(cmd + 6);
        if (s_angle < 0) s_angle = 0;
        if (s_angle > 180) s_angle = 180;
    } else if (strncmp(cmd, "color=", 6) == 0) {
        snprintf(s_color, sizeof(s_color), "%.15s", cmd + 6);
    } else {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "unknown command");
    }
    if (tg_lamp_apply != NULL) {
        tg_lamp_apply(s_power, s_brightness, s_angle, s_color);
    }
    char buf[160];
    int n = snprintf(buf, sizeof(buf), "{\"ok\":1,\"power\":%d,\"brightness\":%d,\"angle\":%d,\"color\":\"%s\"}",
                     s_power, s_brightness, s_angle, s_color);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static void start_http(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable = true;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed");
        return;
    }
    const httpd_uri_t u_id = { .uri = "/id", .method = HTTP_GET, .handler = http_id };
    const httpd_uri_t u_state = { .uri = "/state", .method = HTTP_GET, .handler = http_state };
    const httpd_uri_t u_rec = { .uri = "/rec", .method = HTTP_GET, .handler = http_rec };
    const httpd_uri_t u_wav = { .uri = "/wav", .method = HTTP_GET, .handler = http_wav };
    const httpd_uri_t u_music = { .uri = "/music", .method = HTTP_GET, .handler = http_music };
    const httpd_uri_t u_cmd = { .uri = "/cmd", .method = HTTP_GET, .handler = http_cmd };
    const httpd_uri_t u_cmd_post = { .uri = "/cmd", .method = HTTP_POST, .handler = http_cmd };
    httpd_register_uri_handler(server, &u_id);
    httpd_register_uri_handler(server, &u_state);
    httpd_register_uri_handler(server, &u_rec);
    httpd_register_uri_handler(server, &u_wav);
    httpd_register_uri_handler(server, &u_music);
    httpd_register_uri_handler(server, &u_cmd);
    httpd_register_uri_handler(server, &u_cmd_post);
    ESP_LOGI(TAG, "http control on :80 (/id /state /cmd /music /rec /wav)");
}

/* ------------------------------------------------------------------- start */

void tg_lan_start(void)
{
    if (s_ip_lock == NULL) {
        s_ip_lock = xSemaphoreCreateMutex();
    }
    binding_load();
    pc_link_load();

    char ssid[33], pass[65];
    if (!config_load(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGW(TAG, "no wifi credentials in NVS: run esp32.NVS(\"tgos_lan\") setup from the REPL");
        s_status = 0;
        return;
    }
    ESP_LOGI(TAG, "connecting to '%s'", ssid);

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init) != ESP_OK) {
        ESP_LOGE(TAG, "wifi init failed");
        return;
    }
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL, NULL);

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    size_t n = strlen(ssid);
    if (n > sizeof(wc.sta.ssid)) {
        n = sizeof(wc.sta.ssid);
    }
    memcpy(wc.sta.ssid, ssid, n);
    n = strlen(pass);
    if (n > sizeof(wc.sta.password)) {
        n = sizeof(wc.sta.password);
    }
    memcpy(wc.sta.password, pass, n);
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_start();

    start_http();
    start_bind_server();
    xTaskCreate(discovery_task, "tg_lan_disc", 5120, NULL, 4, NULL);
}

int tg_lan_status(void)
{
    return s_status;
}

const char *tg_lan_ip(void)
{
    return s_ip;
}
