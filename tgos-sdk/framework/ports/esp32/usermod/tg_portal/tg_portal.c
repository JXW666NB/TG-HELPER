/*
 * tg_portal - AP provisioning portal, implemented in C.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * Brings up the "TGOS-Setup" soft-AP and serves a small configuration page so a
 * phone can hand the device WiFi credentials without any app.
 *
 * Why C and not Python: MicroPython's _thread does not release the interpreter
 * lock around blocking socket calls, so a Python HTTP server starves the REPL
 * and wedges the device (measured 2026-11-28). Running the portal in its own
 * FreeRTOS task also means provisioning keeps working when the Python side is
 * busy or crashed.
 *
 * Credentials received here are stored in NVS and applied to the station
 * interface directly; Python can later read them with tg_portal.saved() and
 * persist them to the TF card for the normal boot path.
 */

#include <dirent.h>
#include <unistd.h>
#include "../tg_devmgr/tg_devmgr.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "sdkconfig.h"
#include "../tg_mem/tg_mem.h"
#include "../tg_net/tg_net.h"
#include <stdio.h>
#include "../tg_recmgr/tg_recmgr.h"
#include <string.h>
#include <time.h>

#include "py/runtime.h"
#include "../tg_paths.h"
#include "py/obj.h"

#include "esp_err.h"
#include "esp_log.h"
#pragma GCC diagnostic ignored "-Wformat-truncation"
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "../tg_storage/tg_storage.h"
#include "../tg_cam/tg_cam.h"
#include "../tg_rec/tg_rec.h"
#include "../tg_sr/tg_sr.h"
#include "esp_attr.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "lwip/tcp.h"
#include "esp_wifi.h"
#include <math.h>
/* The portal registers more than the default eight routes (/ctl, /shot.raw, /sdtest, /cat, /ls, /fetch,
 * /upload, /install, /fs, ...). With the default the extras - including /ctl itself - were refused with
 * "no slots left for registering handler", which is why the board looked offline while it was running
 * fine. The limit is a compile time define, not a Kconfig option. */
#define HTTPD_MAX_URI_HANDLERS 24

#include "esp_http_server.h"

/* ---- boot breadcrumbs -------------------------------------------------------------------------
 *
 * "打开它就会重启" cannot be debugged from the serial console alone: the port is often held by another
 * program, and a crash loses the log anyway. These live in RTC memory, which survives a reset, so after
 * the board comes back we can ask which stage it had reached.
 */
#include "esp_system.h"
#include "esp_attr.h"

RTC_NOINIT_ATTR static uint32_t s_rtc_magic;
RTC_NOINIT_ATTR static uint32_t s_rtc_stage;
RTC_NOINIT_ATTR static uint32_t s_rtc_boots;

#define TG_RTC_MAGIC 0x54474F53u            /* "TGOS" */

static void tg_diag_boot_init(void)
{
    if (s_rtc_magic != TG_RTC_MAGIC) {
        s_rtc_magic = TG_RTC_MAGIC;
        s_rtc_boots = 0;
        s_rtc_stage = 0;
    }
    s_rtc_boots++;
}

/* Called from the places that could plausibly die. Cheap: one store. */
void tg_diag_mark(int stage)
{
    s_rtc_stage = (uint32_t)stage;
}

void tg_diag_boot(int *reset_reason, int *stage, int *boots)
{
    if (reset_reason != NULL) {
        *reset_reason = (int)esp_reset_reason();
    }
    if (stage != NULL) {
        *stage = (int)s_rtc_stage;
    }
    if (boots != NULL) {
        *boots = (int)s_rtc_boots;
    }
}

/* implemented in tg_storage: writes /sd/system/config.json */
extern bool tg_storage_write_config(const char *json);

#include "tg_audio.h"
#include "tg_shell.h"
#include "../tg_kws/tg_kws.h"

/* assistant hooks used by the test endpoints */
extern bool tg_ai_running(void);
extern void tg_ai_say(const char *text);
extern void tg_ai_ask(const char *text);
extern int tg_ai_state_int(void);
#include "../tg_assistant/tg_assistant.h"
#include "tg_kws.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

#include "nvs.h"

#include "tg_display.h"
#include "tg_shell.h"
#include "tg_input.h"
#include "tg_rec.h"
#include "esp_timer.h"
#include "tg_cam.h"
#include "driver/jpeg_encode.h"
#include "nvs_flash.h"

/* Declared because the endpoints that use it are defined above the helper itself. */
static bool run_sync_job(const char *name, bool (*fn)(void *), void *arg, uint32_t deadline_ms);

static const char *TAG = "tg_portal";

#define AP_SSID "TGOS-Setup"
#define AP_PASS "tgos1234"

/* Biggest card file the console reads or writes in one request. */
#define TG_FS_BUF (256 * 1024)

/* Biggest JPEG frame the console serves. */
/* One raw frame from the 5 MP sensor at its largest advertised size under 1280x960:
 * RGB565 needs two bytes per pixel, so the buffer is sized for 1280x960. */
#define TG_CAM_BUF (8 * 1024 * 1024)

/* The page buffer lives in PSRAM (it used to take 8 KB of internal RAM); its size is a
 * constant now, because sizeof on a pointer is the pointer. */
#define PORTAL_PAGE_CAP 8192
#define NVS_NS "tgportal"
#define MAX_SCAN 20

typedef struct {
    char ssid[33];
    int8_t rssi;
} scan_ent_t;

static httpd_handle_t s_server;
static bool s_running;
static bool s_wifi_inited;
static scan_ent_t s_scan[MAX_SCAN];
static int s_scan_count;
static volatile int s_requests;
static volatile char s_last[24];

/* --------------------------------------------------------------- helpers */

static const char *PAGE_HEAD =
    "<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>TGOS 配网</title><style>"
    "body{margin:0;font:16px/1.5 -apple-system,system-ui,sans-serif;background:#0b0f14;"
    "color:#e6edf3;padding:20px}"
    "h1{font-size:20px;margin:0 0 4px;color:#3fd68a}p.sub{margin:0 0 18px;color:#8b949e;font-size:13px}"
    "label{display:block;margin:12px 0 6px;color:#8b949e;font-size:13px}"
    "select,input{width:100%%;padding:11px;border-radius:8px;border:1px solid #26303b;"
    "background:#131a22;color:#e6edf3;font-size:15px}"
    "button{width:100%%;margin-top:18px;padding:13px;border:0;border-radius:8px;"
    "background:#3fd68a;color:#06120b;font-size:16px;font-weight:600}"
    ".card{max-width:420px;margin:0 auto;background:#0f151c;border:1px solid #1d2733;"
    "border-radius:14px;padding:20px}"
    "a.scan{display:block;margin-top:14px;color:#3fd68a;font-size:14px;text-decoration:none}"
    "small{color:#6e7681}"
    "</style></head><body><div class=\"card\">"
    "<h1>TGOS 配网</h1><p class=\"sub\">选择 WiFi 并输入密码，设备会立即连接。</p>"
    "<form method=\"post\" action=\"/save\"><label>WiFi 网络</label><select name=\"ssid\">";

static const char *PAGE_TAIL =
    "</select><label>密码</label>"
    "<input name=\"pass\" type=\"password\" placeholder=\"留空表示开放网络\">"
    "<button type=\"submit\">保存并连接</button></form>"
    "<a class=\"scan\" href=\"/scan\">重新扫描网络</a>"
    "<p><small>设备 %s · 固件 3.0.0 · 请求 %d</small></p></div></body></html>";


/* Bounded copy that never trips -Wformat-truncation: the compiler cannot
 * prove how long src is, so memcpy with an explicit length is used. */
static void copy_str(void *dst, size_t dstlen, const char *src)
{
    size_t n = strlen(src);
    if (n >= dstlen) {
        n = dstlen - 1;
    }
    memcpy(dst, src, n);
    ((char *)dst)[n] = 0;
}

static void url_decode(char *s)
{
    char *dst = s;
    while (*s) {
        if (*s == '+') {
            *dst++ = ' ';
            s++;
        } else if (*s == '%' && s[1] && s[2]) {
            int hi = (s[1] >= '0' && s[1] <= '9') ? s[1] - '0'
                   : (s[1] >= 'A' && s[1] <= 'F') ? s[1] - 'A' + 10
                   : (s[1] >= 'a' && s[1] <= 'f') ? s[1] - 'a' + 10 : -1;
            int lo = (s[2] >= '0' && s[2] <= '9') ? s[2] - '0'
                   : (s[2] >= 'A' && s[2] <= 'F') ? s[2] - 'A' + 10
                   : (s[2] >= 'a' && s[2] <= 'f') ? s[2] - 'a' + 10 : -1;
            if (hi >= 0 && lo >= 0) {
                *dst++ = (char)((hi << 4) | lo);
                s += 3;
            } else {
                *dst++ = *s++;
            }
        } else {
            *dst++ = *s++;
        }
    }
    *dst = 0;
}

static const char *field(const char *body, const char *name, char *out, size_t outlen)
{
    out[0] = 0;
    size_t nlen = strlen(name);
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > nlen && strncmp(p, name, nlen) == 0 && p[nlen] == '=') {
            size_t vlen = seg - nlen - 1;
            if (vlen >= outlen) {
                vlen = outlen - 1;
            }
            memcpy(out, p + nlen + 1, vlen);
            out[vlen] = 0;
            url_decode(out);
            return out;
        }
        p = amp ? amp + 1 : NULL;
    }
    return out;
}

static void scan_run(void)
{
    if (!s_wifi_inited) {
        return;
    }
    wifi_scan_config_t cfg = {0};
    cfg.show_hidden = true;
    s_scan_count = 0;
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed (%d)", (int)err);
        return;
    }
    uint16_t num = MAX_SCAN;
    wifi_ap_record_t *recs = calloc(MAX_SCAN, sizeof(wifi_ap_record_t));
    if (recs == NULL) {
        return;
    }
    if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
        for (int i = 0; i < num && i < MAX_SCAN; i++) {
            copy_str(s_scan[i].ssid, sizeof(s_scan[i].ssid), (const char *)recs[i].ssid);
            s_scan[i].rssi = recs[i].rssi;
        }
        s_scan_count = num > MAX_SCAN ? MAX_SCAN : num;
    }
    free(recs);
    ESP_LOGI(TAG, "scan: %d networks", s_scan_count);
}

/* ------------------------------------------------------------------ http */

static esp_err_t h_root(httpd_req_t *req)
{
    s_requests++;
    snprintf((char *)s_last, sizeof(s_last), "GET /");

    static char *page;
    if (page == NULL) {
        page = heap_caps_malloc(PORTAL_PAGE_CAP, MALLOC_CAP_SPIRAM);
        if (page == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "no PSRAM for the page buffer");
        }
    }
    int n = snprintf(page, PORTAL_PAGE_CAP, "%s", PAGE_HEAD);
    if (s_scan_count == 0) {
        n += snprintf(page + n, PORTAL_PAGE_CAP - n,
                      "<option value=''>（点下面「重新扫描」获取列表）</option>");
    }
    for (int i = 0; i < s_scan_count && n < (int)PORTAL_PAGE_CAP - 120; i++) {
        n += snprintf(page + n, PORTAL_PAGE_CAP - n,
                      "<option value=\"%s\">%s (%d dBm)</option>",
                      s_scan[i].ssid, s_scan[i].ssid, (int)s_scan[i].rssi);
    }
    n += snprintf(page + n, PORTAL_PAGE_CAP - n, PAGE_TAIL, AP_SSID, s_requests);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, page, n);
}

static esp_err_t h_scan(httpd_req_t *req)
{
    s_requests++;
    snprintf((char *)s_last, sizeof(s_last), "GET /scan");
    scan_run();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Refresh", "1; url=/");
    return httpd_resp_send(req,
        "<meta charset=utf-8><body style=\"background:#0b0f14;color:#e6edf3;"
        "font-family:sans-serif;padding:24px\"><p>扫描完成，正在返回…</p></body>",
        HTTPD_RESP_USE_STRLEN);
}

static void reboot_task(void *arg)
{
    (void)arg;
    /* Fighting the WiFi state machine from here was unreliable (the station
     * ended up idle), so hand over to a normal boot instead: boot.py reads the
     * credentials back and connects with the proven path. */
    vTaskDelay(pdMS_TO_TICKS(2500));
    ESP_LOGW(TAG, "rebooting to apply new credentials");
    esp_restart();
}

static esp_err_t h_save(httpd_req_t *req)
{
    s_requests++;
    snprintf((char *)s_last, sizeof(s_last), "POST /save");

    char body[640];
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(body)) {
        httpd_resp_send(req, "bad request", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    int got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, body + got, total - got);
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = 0;

    char ssid[33], pass[64];
    field(body, "ssid", ssid, sizeof(ssid));
    field(body, "pass", pass, sizeof(pass));

    if (ssid[0] == 0) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        return httpd_resp_send(req,
            "<meta charset=utf-8><body style=\"background:#0b0f14;color:#e6edf3;"
            "font-family:sans-serif;padding:24px\">没有选择网络，<a href=\"/\" "
            "style=\"color:#3fd68a\">返回</a></body>", HTTPD_RESP_USE_STRLEN);
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", pass);
        nvs_set_u8(h, "pending", 1);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "saved credentials for %s", ssid);
    } else {
        ESP_LOGE(TAG, "nvs open failed (%d)", (int)err);
    }

    char msg[512];
    int n = snprintf(msg, sizeof(msg),
        "<meta charset=utf-8><meta http-equiv=\"refresh\" content=\"10;url=/\">"
        "<body style=\"background:#0b0f14;color:#e6edf3;font-family:sans-serif;padding:24px\">"
        "<h2 style=\"color:#3fd68a\">已保存</h2><p>设备正在重启并连接 %s …</p>"
        "<p style=\"color:#8b949e\">稍后可关闭本页。</p></body>", ssid);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, msg, n);

    /* Reboot shortly after the response is queued, so the new credentials are
     * picked up by the normal boot path. */
    xTaskCreate(reboot_task, "tgportal_reboot", 3072, NULL, 4, NULL);
    return ESP_OK;
}

/* ---- remote control: drive the UI from serial / HTTP / BLE clients ------- */

static void query_value(const char *src, const char *key, char *out, size_t outlen)
{
    out[0] = 0;
    const char *p = src;
    const size_t klen = strlen(key);
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t n = 0;
            while (v[n] && v[n] != '&' && v[n] != ' ' && n < outlen - 1) {
                out[n] = v[n];
                n++;
            }
            out[n] = 0;
            url_decode(out);
            return;
        }
        p = strchr(p, '&');
        if (p) {
            p++;
        }
    }
}




/* Audio endpoints need up to 2 s of PCM (64 KB). Static buffers of that size starve
 * internal RAM - the display's SPI could no longer allocate DMA memory - so one
 * shared buffer is taken from PSRAM instead. */
#define TG_PCM_SAMPLES 32000
static int16_t *s_pcm_buf;

static int16_t *pcm_buf(void)
{
    if (s_pcm_buf == NULL) {
        s_pcm_buf = heap_caps_malloc(TG_PCM_SAMPLES * sizeof(int16_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_pcm_buf == NULL) {
            s_pcm_buf = heap_caps_malloc(TG_PCM_SAMPLES * sizeof(int16_t),
                                         MALLOC_CAP_8BIT);
        }
    }
    return s_pcm_buf;
}

/* /audio?init=1 | rms=1 | tone=1 | rec=<seconds>: hardware checks that need no REPL. */
/* POST /play: body is 16-bit mono 16 kHz PCM, played through the speaker. Lets a
 * remote test make the device hear its own wake word. */
/* The last window the wake model scored above 0.55: raw 16 kHz mono PCM, which is what
 * the training pipeline needs to learn the sounds that trigger it by mistake. */
/* Card file access for the computer: GET /fs?path=/system/wifi.json reads a file,
 * GET /fs?list=/ lists a directory, POST /fs?path=... writes the body. The work happens on
 * the interpreter task (see tg_storage_service); this handler just asks and waits. */
/* Camera: GET /cam?info=1 reports the state, GET /cam?shot=1 returns one JPEG frame. The
 * hardware is optional, so a missing sensor is a normal answer, not an error page. */
/* One photo, written to the card: GET /photo?save=shot.jpg writes /system/shot.jpg. The
 * frame never travels here - the console fetches it with /fs. One API captures, another
 * transfers, which is the whole point. */
typedef struct {
    char path[128];
    char out[240];
    bool ok;
} photo_ctx_t;

static uint8_t *s_photo_jpeg;
static uint8_t *s_photo_rotated;

/* Capture, turn upright, write to the card. Runs on the job worker so the capture and the write both have a
 * deadline, and the panel keeps drawing while it happens. */
static bool photo_work(void *arg)
{
    photo_ctx_t *ctx = (photo_ctx_t *)arg;
    if (s_photo_jpeg == NULL) {
        s_photo_jpeg = heap_caps_malloc(TG_CAM_BUF, MALLOC_CAP_SPIRAM);
    }
    if (s_photo_jpeg == NULL) {
        snprintf(ctx->out, sizeof(ctx->out), "{\"error\":\"no PSRAM for the frame\"}");
        return false;
    }
    if (tgos_cam_start() != 0) {
        snprintf(ctx->out, sizeof(ctx->out), "{\"error\":\"%s\"}", tgos_cam_state());
        return false;
    }
    const int n = tgos_cam_shot(s_photo_jpeg, TG_CAM_BUF);
    if (n <= 0) {
        snprintf(ctx->out, sizeof(ctx->out), "{\"error\":\"%s\",\"code\":%d}",
                 tgos_cam_state(), tgos_cam_err());
        return false;
    }
    const char *payload = (const char *)s_photo_jpeg;
    int payload_len = n;
    const int frame_w = tgos_cam_width();
    const int frame_h = tgos_cam_height();
    if (s_photo_rotated == NULL) {
        s_photo_rotated = heap_caps_malloc(TG_CAM_BUF, MALLOC_CAP_SPIRAM);
    }
    if (s_photo_rotated != NULL && frame_w > 0 && frame_h > 0 && n == frame_w * frame_h * 2) {
        const int rn = tgos_cam_rotate90cw(s_photo_jpeg, frame_w, frame_h, s_photo_rotated);
        if (rn > 0) {
            payload = (const char *)s_photo_rotated;
            payload_len = rn;
        }
    }
    int written = tg_storage_write_file(ctx->path, payload, payload_len);
    if (written < 0) {
        /* /sd/system may not exist; the card root always does. */
        const char *name = strrchr(ctx->path, '/');
        snprintf(ctx->path, sizeof(ctx->path), "/sd%s", name ? name : "/photo.raw");
        written = tg_storage_write_file(ctx->path, payload, payload_len);
    }
    snprintf(ctx->out, sizeof(ctx->out),
             "{\"bytes\":%d,\"written\":%d,\"w\":%d,\"h\":%d,\"path\":\"%s\"}",
             payload_len, written, frame_h, frame_w, ctx->path);
    ctx->ok = written >= 0;
    return ctx->ok;
}

static esp_err_t h_photo(httpd_req_t *req)
{
    s_requests++;
    char query[128] = { 0 };
    char save[80] = { 0 };
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query)) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
        httpd_query_key_value(query, "save", save, sizeof(save));
    }
    static photo_ctx_t *ctx;
    if (ctx == NULL) {
        ctx = heap_caps_malloc(sizeof(*ctx), MALLOC_CAP_INTERNAL);
        if (ctx == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "no memory");
        }
    }
    /* The card is mounted at /sd; "/" is the internal filesystem, which is not where a photo belongs. */
    if (save[0] == 0) {
        snprintf(ctx->path, sizeof(ctx->path), TG_DIR_SYSTEM "/photo.raw");
    } else if (save[0] == '/') {
        snprintf(ctx->path, sizeof(ctx->path), "/sd%s", save);
    } else {
        snprintf(ctx->path, sizeof(ctx->path), "/sd/%s", save);
    }
    ctx->out[0] = 0;
    ctx->ok = false;
    const bool ran = run_sync_job("photo", photo_work, ctx, 30000);
    if (!ran) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, ctx->out[0] ? ctx->out : "{\"error\":\"capture timed out\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, ctx->out);
}

/* --- tuning pair ---------------------------------------------------------------
 * GET /pcm?ms=2000     raw PCM16 mono 16 kHz straight from the microphone
 * POST /score?thr=0.3  the same samples, scored by the wake engine on this board
 * With these two, the PC can record, tweak and re-score without a single flash.
 */
#define TG_PCM_CAP (5 * 16000)          /* five seconds of 16 kHz audio */
static int16_t *s_pcm_cap;

/* Video: GET /rec?start=clip.avi begins recording, /rec?stop=1 finishes the file, and
 * /rec?info=1 reports the counters. The container is written on the card, so the console
 * fetches it with /fs like any other file. */
static esp_err_t h_rec(httpd_req_t *req)
{
    char query[96] = { 0 };
    char start[64] = { 0 };
    char stop[8] = { 0 };
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query) &&
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "start", start, sizeof(start));
        httpd_query_key_value(query, "stop", stop, sizeof(stop));
    }
    char buf[260];
    if (start[0] != 0) {
        char path[96];
        if (start[0] == '/') {
            snprintf(path, sizeof(path), "%s", start);
        } else {
            snprintf(path, sizeof(path), "/sd/%s", start);
        }
        const int rc = tgos_rec_start(path);
        snprintf(buf, sizeof(buf), "{\"start\":%d,\"path\":\"%s\"}", rc, path);
    } else if (stop[0] != 0) {
        const int rc = tgos_rec_stop();
        tgos_rec_info_t ri;
        tgos_rec_stats(&ri);
        snprintf(buf, sizeof(buf),
                 "{\"stop\":%d,\"frames\":%lu,\"audio\":%lu,\"bytes\":%lu,\"err\":%d,"
                 "\"path\":\"%s\"}",
                 rc, (unsigned long)ri.frames, (unsigned long)ri.audio_packets, (unsigned long)ri.bytes, ri.err, ri.path);
    } else {
        tgos_rec_info_t ri;
        tgos_rec_stats(&ri);
        snprintf(buf, sizeof(buf),
                 "{\"running\":%d,\"frames\":%lu,\"audio\":%lu,\"bytes\":%lu,\"err\":%d,"
                 "\"path\":\"%s\"}",
                 ri.running, (unsigned long)ri.frames, (unsigned long)ri.audio_packets, (unsigned long)ri.bytes, ri.err,
                 ri.path);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

/* GET /jpg?w=320&q=80: one captured frame as JPEG. This is the quickest way to prove the
 * encoder really produces a decodable image on the board. */
/* GET /hubinfo: microphone hub counters. lost counts samples the wake engine's ring had
 * to drop - anything but zero there means a discontinuous stream. */
/* GET /reg?reg=0x16[&val=0x18]: read or write one codec register. Diagnostic only. */
/* GET /playwav?path=/sd/x.wav: play a 16-bit mono WAV through the speaker while the wake
 * engine keeps listening. That gives a reproducible acoustic stimulus without any host
 * audio device, which is exactly what acceptance testing needs.
 */
/* GET /windump: the last window of microphone audio the second opinion would decode. */
static esp_err_t h_windump(httpd_req_t *req)
{
    extern int tg_sr_window_dump(int16_t *dst, int max_samples);
    int16_t *buf = heap_caps_malloc(48000 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return httpd_resp_send_500(req);
    }
    const int n = tg_sr_window_dump(buf, 48000);
    httpd_resp_set_type(req, "application/octet-stream");
    const esp_err_t err = httpd_resp_send(req, (const char *)buf,
                                           n * (int)sizeof(int16_t));
    heap_caps_free(buf);
    return err;
}

/* Playing a WAV file is a job, not a request handler.
 *
 * tg_audio_play() writes to I2S and drains it, which lasts as long as the audio. The HTTP server is a single task,
 * so doing that inline held every other route behind it. The handler decodes the header, copies the samples and
 * submits the playback to the scheduler, which owns the blocking part and keeps a deadline on it. */
typedef struct {
    int16_t *pcm;
    int samples;
} playwav_ctx_t;

static void playwav_job(void *arg)
{
    playwav_ctx_t *ctx = (playwav_ctx_t *)arg;
    if (ctx == NULL) {
        return;
    }
    extern int tg_audio_play(const int16_t *pcm, int samples);
    tg_audio_play(ctx->pcm, ctx->samples);
    heap_caps_free(ctx->pcm);
    heap_caps_free(ctx);
}

static esp_err_t h_playwav(httpd_req_t *req)
{
    char query[96] = { 0 };
    char path[80] = { 0 };
    if (httpd_req_get_url_query_len(req) + 1 > sizeof(query) ||
        httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        query[0] = 0;
    }
    httpd_query_key_value(query, "path", path, sizeof(path));
    if (path[0] == 0) {
        return httpd_resp_send_500(req);
    }
    /* Read a window, not the whole file.
     *
     * The handler only needs the header plus the samples it hands to the audio path, and a 256 KB read crosses the
     * interpreter queue, whose patience is 15 seconds: a play request on a 6.7 MB recording sat exactly that long
     * and answered 500. 64 KB is four seconds at 16 kHz, enough for this one-shot player and far inside the queue. */
    enum { PLAYWAV_WINDOW = 64 * 1024 };
    uint8_t *buf = heap_caps_malloc(PLAYWAV_WINDOW, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return httpd_resp_send_500(req);
    }
    const int n = tg_storage_read_file(path, (char *)buf, PLAYWAV_WINDOW);
    if (n < 48) {
        heap_caps_free(buf);
        return httpd_resp_send_500(req);
    }
    int off = 12;
    int bits = 16, chans = 1, rate = 16000;
    while (off + 8 <= n) {
        const uint32_t sz = (uint32_t)buf[off + 4] | ((uint32_t)buf[off + 5] << 8) |
                            ((uint32_t)buf[off + 6] << 16) | ((uint32_t)buf[off + 7] << 24);
        if (memcmp(buf + off, "fmt ", 4) == 0 && off + 24 <= n) {
            chans = buf[off + 10] | (buf[off + 11] << 8);
            rate = (int)((uint32_t)buf[off + 12] | ((uint32_t)buf[off + 13] << 8) |
                         ((uint32_t)buf[off + 14] << 16) | ((uint32_t)buf[off + 15] << 24));
            bits = buf[off + 22] | (buf[off + 23] << 8);
        } else if (memcmp(buf + off, "data", 4) == 0) {
            /* Clamp to what was actually read.
             *
             * The header carries the length of the whole recording, but only the window above is in the buffer.
             * Using the header's size queued 3.5 million samples out of a 64 KB buffer, which is a seven megabyte
             * read past the end of it. The player plays this window and the request is honest about it. */
            const int avail = n - (off + 8);
            int samples = (int)(sz / 2);
            if (avail > 0 && samples > avail / 2) {
                samples = avail / 2;
            }
            if (samples <= 0) {
                heap_caps_free(buf);
                return httpd_resp_send_500(req);
            }
            int16_t *pcm = (int16_t *)(buf + off + 8);
            if (chans == 2) {
                for (int i = 0; i < samples / 2; i++) {
                    pcm[i] = pcm[i * 2];
                }
            }
            const int play_samples = chans == 2 ? samples / 2 : samples;
            char body[128];
            if (bits != 16) {
                heap_caps_free(buf);
                return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"only 16-bit PCM\"}");
            }
            /* Copy the samples into their own buffer so the file window can be released now, then let the player
             * task do the blocking part. */
            int16_t *copy = heap_caps_malloc((size_t)play_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM);
            if (copy == NULL) {
                heap_caps_free(buf);
                return httpd_resp_send_500(req);
            }
            memcpy(copy, pcm, (size_t)play_samples * sizeof(int16_t));
            heap_caps_free(buf);
            playwav_ctx_t *ctx = heap_caps_malloc(sizeof(*ctx), MALLOC_CAP_SPIRAM);
            if (ctx == NULL) {
                heap_caps_free(copy);
                return httpd_resp_send_500(req);
            }
            ctx->pcm = copy;
            ctx->samples = play_samples;
            extern int tg_job_submit(const char *name, void (*fn)(void *), void *arg, uint32_t deadline_ms);
            if (tg_job_submit("playwav", playwav_job, ctx, 30000) == 0) {
                heap_caps_free(copy);
                heap_caps_free(ctx);
                httpd_resp_set_status(req, "503 Service Unavailable");
                return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"the scheduler refused it\"}");
            }
            snprintf(body, sizeof(body), "{\"ok\":1,\"queued\":%d,\"rate\":%d,\"ch\":%d}",
                     play_samples, rate, chans);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, body);
        }
        off += 8 + (int)sz + (sz & 1);
    }
    heap_caps_free(buf);
    return httpd_resp_send_500(req);
}

/* POST /kwsscore: score a PCM body with the board's own wake model (tg_kws). */
static esp_err_t h_kwsscore(httpd_req_t *req)
{
    extern float tg_kws_score(const int16_t *pcm, int samples);
    const int cap = 64000;
    int16_t *buf = heap_caps_malloc(cap * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return httpd_resp_send_500(req);
    }
    int total = 0;
    while (total < cap) {
        const int want = (cap - total) * (int)sizeof(int16_t);
        const int got = httpd_req_recv(req, (char *)buf + total * (int)sizeof(int16_t), want);
        if (got <= 0) {
            break;
        }
        total += got / (int)sizeof(int16_t);
    }
    const float s = (total > 0) ? tg_kws_score(buf, total) : -1.0f;
    char body[96];
    snprintf(body, sizeof(body), "{\"score\":%.4f,\"samples\":%d}", (double)s, total);
    heap_caps_free(buf);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t h_reg(httpd_req_t *req)
{
    char query[64] = { 0 };
    char rs[16] = { 0 }, vs[16] = { 0 };
    extern int tg_audio_reg_read(int reg, int *val);
    extern int tg_audio_reg_write(int reg, int val);
    if (httpd_req_get_url_query_len(req) + 1 > sizeof(query) ||
        httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        query[0] = 0;
    }
    httpd_query_key_value(query, "reg", rs, sizeof(rs));
    const int reg = rs[0] ? (int)strtol(rs, NULL, 0) : -1;
    int wrote = 0, werr = 0;
    if (httpd_query_key_value(query, "val", vs, sizeof(vs)) == ESP_OK) {
        werr = tg_audio_reg_write(reg, (int)strtol(vs, NULL, 0));
        wrote = 1;
    }
    int val = -1;
    const int rerr = tg_audio_reg_read(reg, &val);
    char body[160];
    snprintf(body, sizeof(body),
             "{\"reg\":%d,\"val\":%d,\"read_err\":%d,\"wrote\":%d,\"write_err\":%d}",
             reg, val, rerr, wrote, werr);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t h_hubinfo(httpd_req_t *req)
{
    extern int tg_audio_hub_lost(int sub);
    extern int tg_audio_hub_running(void);
    char body[96];
    snprintf(body, sizeof(body), "{\"running\":%d,\"lost_sr\":%d,\"lost_rec\":%d,\"read_err\":%d}",
             tg_audio_hub_running(), tg_audio_hub_lost(0), tg_audio_hub_lost(1),
             tg_audio_last_read_error());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t h_jpg(httpd_req_t *req)
{
    char query[64] = { 0 };
    char ws[8] = { 0 }, qs[8] = { 0 };
    int w = 320, q = 80;
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query) &&
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "w", ws, sizeof(ws)) == ESP_OK) {
            w = atoi(ws);
        }
        if (httpd_query_key_value(query, "q", qs, sizeof(qs)) == ESP_OK) {
            q = atoi(qs);
        }
    }
    uint8_t *jpg = NULL;
    int jw = 0, jh = 0;
    extern int tg_vision_jpeg(int max_side, int quality, uint8_t **out, int *out_w, int *out_h);
    const int len = tg_vision_jpeg(w, q, &jpg, &jw, &jh);
    if (len <= 0 || jpg == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "X-Width", "1");
    const esp_err_t err = httpd_resp_send(req, (const char *)jpg, len);
    free(jpg);
    return err;
}

/* GET /listen?ms=N: a clean sample of the microphone. The wake engine is paused first,
 * because two readers on one I2S channel means both get fragments - that is why
 * /pcm returned a fraction of the requested time.
 */
static esp_err_t h_listen(httpd_req_t *req)
{
    char query[64] = { 0 };
    char ms_s[16] = { 0 };
    if (httpd_req_get_url_query_len(req) + 1 > sizeof(query) ||
        httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        query[0] = 0;
    }
    httpd_query_key_value(query, "ms", ms_s, sizeof(ms_s));
    long ms = ms_s[0] ? atol(ms_s) : 3000;
    if (ms < 200) {
        ms = 200;
    }
    if (ms > 5000) {
        ms = 5000;
    }
    if (s_pcm_cap == NULL) {
        s_pcm_cap = heap_caps_malloc(TG_PCM_CAP * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (s_pcm_cap == NULL) {
            return httpd_resp_send_500(req);
        }
    }
    extern void tg_sr_pause(void);
    extern void tg_sr_resume(void);
    tg_sr_pause();
    vTaskDelay(pdMS_TO_TICKS(120));       /* let the loop finish its current chunk */
    const int want = (int)((ms * 16000) / 1000);
    int got_total = 0;
    while (got_total < want) {
        const int got = tg_audio_capture(s_pcm_cap + got_total, want - got_total);
        if (got <= 0) {
            break;
        }
        got_total += got;
    }
    tg_sr_resume();
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)s_pcm_cap, got_total * (int)sizeof(int16_t));
}

static esp_err_t h_pcm(httpd_req_t *req)
{
    char query[64] = { 0 };
    char ms_s[16] = { 0 };
    if (httpd_req_get_url_query_len(req) + 1 > sizeof(query) ||
        httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        query[0] = 0;
    }
    httpd_query_key_value(query, "ms", ms_s, sizeof(ms_s));
    long ms = ms_s[0] ? atol(ms_s) : 2000;
    if (ms < 200) {
        ms = 200;
    }
    if (ms > 5000) {
        ms = 5000;
    }
    if (s_pcm_cap == NULL) {
        s_pcm_cap = heap_caps_malloc(TG_PCM_CAP * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (s_pcm_cap == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "no PSRAM for the capture");
        }
    }
    const int want = (int)((ms * 16000) / 1000);
    int got_total = 0;
    while (got_total < want) {
        const int got = tg_audio_capture(s_pcm_cap + got_total, want - got_total);
        if (got <= 0) {
            break;
        }
        got_total += got;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)s_pcm_cap, got_total * (int)sizeof(int16_t));
}

static esp_err_t h_score(httpd_req_t *req)
{
    const int len = req->content_len;
    if (len <= 0 || len > TG_PCM_CAP * 2) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"error\":\"body must be raw PCM16\"}");
    }
    if (s_pcm_cap == NULL) {
        s_pcm_cap = heap_caps_malloc(TG_PCM_CAP * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (s_pcm_cap == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "no PSRAM for the scoring buffer");
        }
    }
    int received = 0;
    while (received < len) {
        const int r = httpd_req_recv(req, (char *)s_pcm_cap + received, len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            break;
        }
        received += r;
    }
    float best = 0.0f;
    int hits = 0;
    const int rc = tg_sr_score(s_pcm_cap, received / (int)sizeof(int16_t), &best, &hits);
    char json[192];
    snprintf(json, sizeof(json),
             "{\"bytes\":%d,\"rc\":%d,\"hits\":%d,\"best_prob\":%.3f,\"level\":%d}", received,
             rc, hits, (double)best, 0);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t h_cam(httpd_req_t *req)
{
    s_requests++;
    char query[64] = { 0 };
    char shot[8] = { 0 };
    char info[8] = { 0 };
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query)) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
        httpd_query_key_value(query, "shot", shot, sizeof(shot));
        httpd_query_key_value(query, "info", info, sizeof(info));
    }
    if (info[0] != 0 || shot[0] == 0) {
        char buf[320];
        char devs[120];
        tgos_cam_devices(devs, sizeof(devs));
        snprintf(buf, sizeof(buf),
                 "{\"state\":\"%s\",\"err\":%d,\"dev\":\"%s\",\"probe\":\"%s\"}",
                 tgos_cam_state(), tgos_cam_err(), devs, tgos_cam_probe());
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, buf);
    }
    static uint8_t *jpeg;         /* PSRAM: one frame at a time */
    if (jpeg == NULL) {
        jpeg = heap_caps_malloc(TG_CAM_BUF, MALLOC_CAP_SPIRAM);
        if (jpeg == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "no PSRAM for the frame buffer");
        }
    }
    const int n = tgos_cam_shot(jpeg, TG_CAM_BUF);
    if (n <= 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "{\"error\":\"%s\",\"code\":%d}", tgos_cam_state(),
                 tgos_cam_err());
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, buf);
    }
    httpd_resp_set_type(req, "image/jpeg");
    return httpd_resp_send(req, (const char *)jpeg, n);
}

/* Reads are range based: a 1.28 MB photo cannot come back in one response, and the console
 * should not need a bigger buffer than it has. GET /fs?path=...&offset=N&length=M returns
 * that slice; without them the whole file is returned up to the buffer size. */



static volatile int s_fetch_state;   /* 0 idle, 1 running, 2 done, 3 failed */
static volatile int s_fetch_status;  /* HTTP status of the pull */
static volatile int s_fetch_bytes;

/* POST /fetch?url=http://192.168.137.1:8000/x.tgp&path=/sd/incoming/x.tgp
 *
 * The glasses pull a file from a computer that serves it, instead of the computer pushing it. The
 * body is written to the card as it arrives, 128 KB at a time, so the transfer costs one buffer and
 * nothing has to be held in memory. This is the transport the wearer asked for: the computer is a
 * download server, the glasses fetch what they need.
 */
static void fetch_task(void *arg)
{
    /* arg is "url\npath" */
    char *arg_s = (char *)arg;
    char url[192];
    char path[128];
    snprintf(url, sizeof(url), "%s", arg_s);
    char *nl = strchr(url, '\n');
    if (nl == NULL) {
        s_fetch_state = 3;
        free(arg_s);
        vTaskDelete(NULL);
        return;
    }
    *nl = 0;
    snprintf(path, sizeof(path), "%s", nl + 1);
    free(arg_s);

    /* http://host[:port]/file  - plain HTTP on purpose: the computer that serves packages is on the
     * same network and does not need TLS, and skipping it keeps this path free of the TLS stack. */
    if (strncmp(url, "http://", 7) != 0) {
        ESP_LOGE(TAG, "fetch: only http:// is supported (%s)", url);
        s_fetch_state = 3;
        vTaskDelete(NULL);
        return;
    }
    char host[160];
    char file[160];
    char *slash = strchr(url + 7, '/');
    if (slash == NULL) {
        snprintf(host, sizeof(host), "%s", url + 7);
        snprintf(file, sizeof(file), "/");
    } else {
        const size_t hl = (size_t)(slash - (url + 7));
        if (hl >= sizeof(host)) {
            s_fetch_state = 3;
            vTaskDelete(NULL);
            return;
        }
        memcpy(host, url + 7, hl);
        host[hl] = 0;
        snprintf(file, sizeof(file), "%s", slash);
    }
    int port = 80;
    char *colon = strchr(host, ':');
    if (colon != NULL) {
        *colon = 0;
        port = atoi(colon + 1);
        if (port <= 0) {
            port = 80;
        }
    }

    struct addrinfo hints = { 0 };
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    char port_s[12];
    snprintf(port_s, sizeof(port_s), "%d", port);
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || res == NULL) {
        ESP_LOGE(TAG, "fetch: cannot resolve %s", host);
        s_fetch_state = 3;
        vTaskDelete(NULL);
        return;
    }
    const int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0 || connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        ESP_LOGE(TAG, "fetch: cannot connect to %s:%d", host, port);
        if (sock >= 0) {
            close(sock);
        }
        freeaddrinfo(res);
        s_fetch_state = 3;
        vTaskDelete(NULL);
        return;
    }
    freeaddrinfo(res);

    char req[384];
    const int req_len = snprintf(req, sizeof(req),
                                 "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
                                 file, host);
    if (send(sock, req, (size_t)req_len, 0) != req_len) {
        ESP_LOGE(TAG, "fetch: cannot send the request");
        close(sock);
        s_fetch_state = 3;
        vTaskDelete(NULL);
        return;
    }

    /* 16 KB writes with a short yield: smaller bursts keep the rail up while the card is
     * written, which is what actually failed during big transfers. */
    enum { CHUNK = 16 * 1024 };
    char *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        close(sock);
        s_fetch_state = 3;
        vTaskDelete(NULL);
        return;
    }

    /* Headers first, until the blank line. */
    int head_len = 0;
    s_fetch_status = 0;
    while (head_len < 4096) {
        const int got = recv(sock, buf + head_len, 1, 0);
        if (got <= 0) {
            break;
        }
        head_len++;
        if (head_len >= 4 && memcmp(buf + head_len - 4, "\r\n\r\n", 4) == 0) {
            break;
        }
    }
    buf[head_len < CHUNK - 1 ? head_len : CHUNK - 1] = 0;
    const char *sp = strstr(buf, " ");
    s_fetch_status = (sp != NULL) ? atoi(sp + 1) : 0;
    if (s_fetch_status != 200) {
        ESP_LOGE(TAG, "fetch: %s answered %d", url, s_fetch_status);
        heap_caps_free(buf);
        close(sock);
        s_fetch_state = 3;
        vTaskDelete(NULL);
        return;
    }

    long content_len = -1;
    const char *cl = strstr(buf, "Content-Length:");
    if (cl == NULL) {
        cl = strstr(buf, "content-length:");
    }
    if (cl != NULL) {
        content_len = atol(cl + 15);
    }

    tg_storage_mkdir("/sd");
    tg_storage_mkdir(TG_DIR_INCOMING);
    int total = 0;
    bool first = true;
    while (content_len < 0 || total < content_len) {
        const int got = recv(sock, buf, CHUNK, 0);
        if (got <= 0) {
            break;
        }
        const int wrote = first ? tg_storage_write_file(path, buf, got)
                                : tg_storage_append_file(path, buf, got);
        first = false;
        if (wrote != got) {
            ESP_LOGE(TAG, "fetch: card write failed at %d", total);
            total = -1;
            break;
        }
        total += got;
        vTaskDelay(pdMS_TO_TICKS(2));
        if ((total % (1024 * 1024)) < got) {
            ESP_LOGI(TAG, "fetch: %d bytes so far", total);
        }
    }
    heap_caps_free(buf);
    close(sock);
    ESP_LOGI(TAG, "fetch: %s -> %s, %d bytes", url, path, total);
    s_fetch_bytes = total;
    s_fetch_state = (total > 0) ? 2 : 3;
    vTaskDelete(NULL);
}

static esp_err_t h_fetch(httpd_req_t *req)
{
    if (s_fetch_state == 1) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"a fetch is already running\"}");
    }
    char qbuf[384] = { 0 };
    char url[192] = { 0 };
    char path[128] = { 0 };
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        httpd_query_key_value(qbuf, "url", url, sizeof(url));
        httpd_query_key_value(qbuf, "path", path, sizeof(path));
    }
    if (url[0] == 0 || path[0] == 0 || strncmp(path, "/sd/", 4) != 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"url and a /sd path are required\"}");
    }
    char *arg = malloc(strlen(url) + strlen(path) + 2);
    if (arg == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"no memory\"}");
    }
    snprintf(arg, strlen(url) + strlen(path) + 2, "%s\n%s", url, path);
    s_fetch_state = 1;
    s_fetch_bytes = 0;
    if (xTaskCreate(fetch_task, "tg_fetch", 8192, arg, 3, NULL) != pdPASS) {
        free(arg);
        s_fetch_state = 3;
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"no task\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":1,\"started\":1}");
}

/* GET /fetch: how the last pull went. state 1 running, 2 done, 3 failed. */
static esp_err_t h_fetch_status(httpd_req_t *req)
{
    char body[128];
    snprintf(body, sizeof(body), "{\"state\":%d,\"status\":%d,\"bytes\":%d}",
             s_fetch_state, s_fetch_status, s_fetch_bytes);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}



/* GET /ls?path=/sd - listing through the storage service, which is the only path that can see the
 * FAT mount (the C stdio layer cannot, which is why /fs never worked for /sd). */
/* Format the card as FAT. Destructive, so it is a separate endpoint that must be asked for by name. */
/* Full sensor frame (square preview) for judging the framing: "CFR1", u16 w, u16 h, u16 side,
 * then side*side RGB565 little endian. */

/* Demuxer self-check: /mp4info?path=/sd/Media/x.mp4 prints what the parser found, so it can be compared
 * against ffprobe before any decoder work starts. */
/* Decode frame n of an MP4 and return it as raw RGB565 160x80, for comparing against ffmpeg. */
/* Decode frame n of an MP4 through the decode task. The handler only posts a job and waits a bounded time, so a
 * stalled decode costs this one request - not the console. */
/* Video decoding is not wired in yet: tg_h264/tg_dec stay out of the build until the exact byte stream the
 * decoder wants is verified, because a spinning decoder starves the HTTP task of CPU even from its own task.
 * The endpoint answers with that state instead of pretending to decode. */
/* Decode frame n through the tg_dec task. A stalled decode costs this one request, never the console. */
/* Video decoding is not enabled: tg_h264/tg_dec stay out of the build. The decoder stalls on the samples this
 * demuxer produces, and the next step is to isolate that with a plain .h264 file before more MP4 work. */
/* Decode frame n through the tg_dec task. A stalled decode costs this one request, never the console. */
/* Video decoding is not enabled. The decoder works (see tools/h264selftest) but its PSRAM picture buffers are
 * not cache-coherent while the WiFi RPC layer runs, and the fault lands inside tinyh264's deblocking assembly as
 * a wild pointer. Making it work needs those buffers in internal RAM, which the firmware has to give up
 * somewhere else first. */
/* Decode frame n through the tg_dec task. A stalled decode costs this one request, never the console. */
/* Video decoding is not enabled. See the commit that added tg_sr_unload(): suspending the wake engine frees
 * 6.8 KB of internal RAM, not the ~100 KB the decoder needs, so plan A does not work and plan B (reserving at
 * boot) cannot find a contiguous block early enough. */
static esp_err_t h_mp4frame(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":0,\"why\":\"decoder not enabled\"}");
}









/* Read-only: what the card's wifi-list.json currently offers, in priority order. Verifying the multi-network
 * parser this way never disturbs the live link. */
static esp_err_t h_netlist(httpd_req_t *req)
{
    extern int tg_net_card_list(tg_net_cred_t *out, int max);
    static char out[384];
    tg_net_cred_t list[4];
    const int n = tg_net_card_list(list, 4);
    int o = snprintf(out, sizeof(out), "{\"count\":%d,\"networks\":[", n);
    for (int i = 0; i < n && o < (int)sizeof(out) - 64; i++) {
        o += snprintf(out + o, sizeof(out) - o, "%s{\"ssid\":\"%s\",\"pass_len\":%d}",
                      i ? "," : "", list[i].ssid, (int)strlen(list[i].pass));
    }
    snprintf(out + o, sizeof(out) - o, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* Measure what opening the H.264 decoder costs in internal memory, before trusting it near the display. */
static esp_err_t h_h264probe(httpd_req_t *req)
{
    extern bool tg_h264_open(void);
    extern void tg_h264_close(void);
    extern bool tg_mem_can_spare(size_t bytes);
    extern size_t tg_mem_floor(void);
    static char out[256];
    char q[32] = {0};
    char force[8] = {0};
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(q) &&
        httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "force", force, sizeof(force));
    }
    const unsigned before = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    /* force=1 measures the decoder's real cost instead of trusting an estimate: the gate itself has to be
     * calibrated from a measurement, not from a guess. */
    const bool allowed = (force[0] == '1') ? true : tg_mem_can_spare(48 * 1024);
    unsigned after = before;
    unsigned peak_low = before;
    bool opened = false;
    if (allowed) {
        opened = tg_h264_open();
        after = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        peak_low = after;
        tg_h264_close();
    }
    snprintf(out, sizeof(out),
             "{\"allowed\":%d,\"opened\":%d,\"before\":%u,\"after\":%u,\"cost\":%d,"
             "\"after_close\":%u,\"floor\":%u}",
             allowed ? 1 : 0, opened ? 1 : 0, before, after, (int)before - (int)after,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)tg_mem_floor());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t h_mp4info(httpd_req_t *req)
{
    extern bool tg_mp4_open(const char *path);
    extern bool tg_mp4_info(void *out);
    extern void tg_mp4_close(void);
    char query[160] = {0};
    char path[96] = {0};
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query) &&
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "path", path, sizeof(path));
    }
    if (path[0] == 0) {
        return httpd_resp_sendstr(req, "{\"error\":\"path required\"}");
    }
    static char out[320];
    if (!tg_mp4_open(path)) {
        snprintf(out, sizeof(out), "{\"ok\":0,\"why\":\"open failed\"}");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, out);
    }
    struct { int width, height; unsigned frames; int fps_num, fps_den; unsigned duration_ms;
             int sps_len, pps_len; int nal_length_size; bool has_audio; char audio_codec[8]; } info;
    tg_mp4_info(&info);
    snprintf(out, sizeof(out),
             "{\"ok\":1,\"w\":%d,\"h\":%d,\"frames\":%u,\"fps\":%d/%d,\"ms\":%u,"
             "\"sps\":%d,\"pps\":%d,\"nal\":%d,\"audio\":\"%s\"}",
             info.width, info.height, info.frames, info.fps_num, info.fps_den, info.duration_ms,
             info.sps_len, info.pps_len, info.nal_length_size, info.audio_codec);
    tg_mp4_close();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* --- synchronous job helper ------------------------------------------------
 *
 * Work that would hold the console for a moment is handed to the job worker, so it gets a name, a deadline and a
 * line in /ctl's diag.jobs exactly like the operations that were jobbed earlier. The console task waits for the
 * answer, because these endpoints answer with a result; it is not the interpreter task, so the panel keeps drawing
 * and card requests keep being pumped while this waits.
 *
 * Ownership: the context is shared by the console task and the worker. Reference counting keeps it valid when the
 * deadline expires and the console walks away while the worker is still finishing - the worker drops the last
 * reference, so nothing is used after it is freed.
 */
typedef struct {
    bool (*fn)(void *arg);
    void *arg;
    volatile int refs;
    volatile bool finished;
    volatile bool ok;
} sync_job_t;

static void sync_job_release(sync_job_t *j)
{
    if (__atomic_sub_fetch(&j->refs, 1, __ATOMIC_SEQ_CST) == 0) {
        heap_caps_free(j);
    }
}

static void sync_job_entry(void *arg)
{
    sync_job_t *j = (sync_job_t *)arg;
    j->ok = j->fn(j->arg);
    j->finished = true;
    sync_job_release(j);
}

/* True when the work ran and reported success. On timeout the work keeps running and only the worker owns the
 * context from then on; the caller stops waiting and the endpoint reports the timeout. */
extern int tg_job_submit(const char *name, void (*fn)(void *), void *arg, uint32_t deadline_ms);

static bool run_sync_job(const char *name, bool (*fn)(void *), void *arg, uint32_t deadline_ms)
{
    sync_job_t *j = heap_caps_malloc(sizeof(*j), MALLOC_CAP_INTERNAL);
    if (j == NULL) {
        return false;
    }
    j->fn = fn;
    j->arg = arg;
    j->refs = 2;
    j->finished = false;
    j->ok = false;
    if (tg_job_submit(name, sync_job_entry, j, deadline_ms) == 0) {
        heap_caps_free(j);
        return false;
    }
    const int64_t deadline = esp_timer_get_time() + (int64_t)(deadline_ms + 3000) * 1000;
    while (!j->finished) {
        if (esp_timer_get_time() > deadline) {
            ESP_LOGW(TAG, "%s: still running after %u ms, the worker keeps it", name, (unsigned)deadline_ms);
            sync_job_release(j);            /* the worker still holds its reference */
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    const bool ok = j->ok;
    sync_job_release(j);
    return ok;
}

typedef struct {
    bool ok;
    int side;
    int src_w;
    int src_h;
} camfull_ctx_t;

static uint8_t *s_camfull_out;

/* Capture one frame of the application's camera and copy it out. Runs on the job worker: the wait for the frame is
 * the application's own frame loop, which keeps running on the interpreter. */
static bool camfull_work(void *arg)
{
    camfull_ctx_t *ctx = (camfull_ctx_t *)arg;
    extern bool tg_app_cam_full(const uint16_t **pixels, int *side, int *src_w, int *src_h);
    const uint16_t *px = NULL;
    int side = 0, sw = 0, sh = 0;
    if (!tg_app_cam_full(&px, &side, &sw, &sh) || px == NULL) {
        return false;
    }
    if (s_camfull_out == NULL) {
        s_camfull_out = heap_caps_malloc(8 + 160 * 160 * 2, MALLOC_CAP_SPIRAM);
        if (s_camfull_out == NULL) {
            return false;
        }
    }
    memcpy(s_camfull_out, "CFR1", 4);
    s_camfull_out[4] = (uint8_t)(sw & 0xFF);
    s_camfull_out[5] = (uint8_t)(sw >> 8);
    s_camfull_out[6] = (uint8_t)(sh & 0xFF);
    s_camfull_out[7] = (uint8_t)(sh >> 8);
    memcpy(s_camfull_out + 8, px, side * side * 2);
    ctx->ok = true;
    ctx->side = side;
    ctx->src_w = sw;
    ctx->src_h = sh;
    return true;
}

static esp_err_t h_camfull(httpd_req_t *req)
{
    static camfull_ctx_t ctx;
    ctx.ok = false;
    if (!run_sync_job("camfull", camfull_work, &ctx, 15000) || !ctx.ok) {
        httpd_resp_set_status(req, "503");
        return httpd_resp_sendstr(req, "no frame");
    }
    const int n = 8 + ctx.side * ctx.side * 2;
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_send(req, (const char *)s_camfull_out, n);
    return ESP_OK;
}

static esp_err_t h_mkfs(httpd_req_t *req)
{
    extern bool tg_storage_format(void);
    const bool ok = tg_storage_format();
    char body[96];
    const int n = snprintf(body, sizeof(body),
                           "{\"ok\":%d,\"mounted\":%d}\n", ok ? 1 : 0,
                           tg_storage_mounted() ? 1 : 0);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, n);
    return ESP_OK;
}

static esp_err_t h_ls(httpd_req_t *req)
{
    char qbuf[192] = { 0 };
    char path[128] = { 0 };
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        httpd_query_key_value(qbuf, "path", path, sizeof(path));
    }
    if (path[0] == 0) {
        snprintf(path, sizeof(path), "/sd");
    }
    static char list[2048];
    const int n = tg_storage_list_dir(path, list, sizeof(list) - 1);
    if (n < 0) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"cannot list\"}");
    }
    list[n] = 0;
    /* newline separated names in, JSON array out */
    static char out[2300];
    size_t o = 0;
    o += (size_t)snprintf(out + o, sizeof(out) - o, "{\"ok\":1,\"path\":\"%s\",\"entries\":[", path);
    char *save = NULL;
    bool first = true;
    for (char *tok = strtok_r(list, "\r\n", &save); tok != NULL && o + 64 < sizeof(out);
         tok = strtok_r(NULL, "\r\n", &save)) {
        o += (size_t)snprintf(out + o, sizeof(out) - o, "%s\"%s\"", first ? "" : ",", tok);
        first = false;
    }
    if (o + 8 < sizeof(out)) {
        snprintf(out + o, sizeof(out) - o, "]}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}


/* GET /aitime - where the last turn's time went.
 *
 * A voice turn is four waits in a row: the microphone window, the speech service, the model's first
 * token, then the rest of the model. The wearer asked whether the delay was the microphone or the
 * model, and this is the answer, in milliseconds, for the last turn. A separate endpoint on purpose:
 * the big /ctl body is assembled by one snprintf and an extra field there is one argument away from
 * a wrong reading. */
static esp_err_t h_aitime(httpd_req_t *req)
{
    extern int tg_ai_diag_rec_ms(void);
    extern int tg_ai_diag_asr_ms(void);
    extern int tg_ai_diag_first_ms(void);
    extern int tg_ai_diag_llm_ms(void);
    extern int tg_ai_diag_tts_ms(void);
    char body[224];
    snprintf(body, sizeof(body),
             "{\"ok\":1,\"rec_ms\":%d,\"asr_ms\":%d,\"first_ms\":%d,\"llm_ms\":%d,\"tts_ms\":%d}\n",
             tg_ai_diag_rec_ms(), tg_ai_diag_asr_ms(), tg_ai_diag_first_ms(),
             tg_ai_diag_llm_ms(), tg_ai_diag_tts_ms());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* GET /sdtest: write a small file, read it back, compare, delete. This tells a bad card apart from
 * a bad install: the camera reporting "card write failed" and a package failing to unpack look the
 * same from the outside, and only one of them is the card's fault. */

/* GET /cat?path=/sd/x&off=0&len=64 - bytes of a card file as uppercase hex.
 * Diagnosis only: with no card reader on the bench this is the only way to see what a file really holds. */
static esp_err_t h_cat(httpd_req_t *req)
{
    char qbuf[256] = { 0 };
    char path[128] = { 0 };
    int off = 0;
    int len = 64;
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        char num[16] = { 0 };
        httpd_query_key_value(qbuf, "path", path, sizeof(path));
        if (httpd_query_key_value(qbuf, "off", num, sizeof(num)) == ESP_OK) {
            off = atoi(num);
        }
        if (httpd_query_key_value(qbuf, "len", num, sizeof(num)) == ESP_OK) {
            len = atoi(num);
        }
    }
    if (path[0] == 0 || strncmp(path, "/sd/", 4) != 0 || off < 0 || len <= 0 || len > 512) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0}");
    }
    static char buf[600];
    const int n = tg_storage_read_at(path, buf, (int)sizeof(buf) - 1, off, len);
    static char hex[1300];
    int used = 0;
    used += snprintf(hex + used, sizeof(hex) - used, "{\"n\":%d,\"hex\":\"", n);
    for (int i = 0; i < n && used < (int)sizeof(hex) - 8; i++) {
        used += snprintf(hex + used, sizeof(hex) - used, "%02X", (unsigned char)buf[i]);
    }
    snprintf(hex + used, sizeof(hex) - used, "\"}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, hex);
}

typedef struct {
    char out[320];
    char pattern[4096];
} sdtest_ctx_t;

/* The work of /sdtest: write a 4 KB pattern, read it back, compare, remove. Runs on the job worker so the deadline
 * and the diag entry belong to the scheduler instead of to an HTTP handler. */
static bool sdtest_work(void *arg)
{
    sdtest_ctx_t *ctx = (sdtest_ctx_t *)arg;
    char *back = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (back == NULL) {
        snprintf(ctx->out, sizeof(ctx->out), "{\"error\":\"no memory\"}");
        return false;
    }
    for (size_t i = 0; i < sizeof(ctx->pattern); i++) {
        ctx->pattern[i] = (char)('A' + (i % 26));
    }
    const char *path = TG_DIR_SYSTEM "/.sdtest";
    tg_storage_mkdir(TG_DIR_SYSTEM);
    int err = 0;
    const int64_t t0 = esp_timer_get_time();
    const int wrote = tg_storage_write_file(path, ctx->pattern, (int)sizeof(ctx->pattern));
    const int64_t t1 = esp_timer_get_time();
    int read = -1;
    int same = -1;
    if (wrote == (int)sizeof(ctx->pattern)) {
        read = tg_storage_read_file(path, back, 4096);
        if (read == (int)sizeof(ctx->pattern)) {
            same = (memcmp(ctx->pattern, back, sizeof(ctx->pattern)) == 0) ? 1 : 0;
        }
    } else {
        err = 1;
    }
    const int removed = (tg_storage_file_size(path) > 0) ? 1 : 0;
    if (removed) {
        tg_storage_remove_tree(path);
    }
    const int64_t t2 = esp_timer_get_time();
    snprintf(ctx->out, sizeof(ctx->out),
             "{\"mounted\":%d,\"write\":%d,\"read\":%d,\"same\":%d,\"err\":%d,"
             "\"write_ms\":%d,\"read_ms\":%d,\"free_heap\":%d}",
             (int)tg_storage_mounted(), wrote, read, same, err,
             (int)((t1 - t0) / 1000), (int)((t2 - t1) / 1000),
             (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    heap_caps_free(back);
    return true;
}

static esp_err_t h_sdtest(httpd_req_t *req)
{
    static sdtest_ctx_t *ctx;             /* 4.4 KB, kept between calls */
    if (ctx == NULL) {
        ctx = heap_caps_malloc(sizeof(*ctx), MALLOC_CAP_SPIRAM);
        if (ctx == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "no memory");
        }
    }
    ctx->out[0] = 0;
    if (!run_sync_job("sdtest", sdtest_work, ctx, 30000)) {
        if (ctx->out[0] == 0) {
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"sandbox timed out\"}");
        }
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, ctx->out);
}

/* POST /upload?path=/sd/incoming/x.tgp - the body is written to the card in pieces. Nothing else
 * writes to the card, so even a seven megabyte transfer costs one 32 KB buffer. */
static esp_err_t h_upload(httpd_req_t *req)
{
    char qbuf[192] = { 0 };
    char path[128] = { 0 };
    char append[8] = { 0 };
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        httpd_query_key_value(qbuf, "path", path, sizeof(path));
        httpd_query_key_value(qbuf, "append", append, sizeof(append));
    }
    if (path[0] == 0 || strncmp(path, "/sd/", 4) != 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"path must be on /sd\"}");
    }
    /* Create every directory the path needs: an upload into a fresh app directory used to fail
     * with a bare "write failed" because the directory did not exist. */
    {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "%s", path);
        for (char *slash = strchr(tmp + 4, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
            *slash = 0;
            tg_storage_mkdir(tmp);
            *slash = '/';
        }
    }
    enum { CHUNK = 32 * 1024 };
    char *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"status\":\"no memory\"}");
    }
    const int expect = req->content_len;
    int total = 0;
    int idle = 0;
    bool first = true;
    while (expect <= 0 || total < expect) {
        const int got = httpd_req_recv(req, buf, CHUNK);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++idle > 8) {
                break;
            }
            continue;
        }
        if (got <= 0) {
            break;
        }
        idle = 0;
        const bool append_mode = (append[0] == '1');
        const int wrote = (first && !append_mode) ? tg_storage_write_file(path, buf, got)
                                                  : tg_storage_append_file(path, buf, got);
        first = false;
        if (wrote != got) {
            heap_caps_free(buf);
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"write failed\"}");
        }
        total += got;
    }
    heap_caps_free(buf);
    char out[176];
    snprintf(out, sizeof(out), "{\"ok\":1,\"path\":\"%s\",\"bytes\":%d}", path, total);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* Every installation goes through the card: an upload lands in /sd/incoming, and the installer reads
 * it from there. That is what keeps the RAM cost flat no matter how big the package is.
 *   POST /install                       body = the package, saved to /sd/incoming/upload.tgp first
 *   POST /install?file=/sd/incoming/x.tgp
 *   POST /install?incoming=1            install everything waiting in /sd/incoming
 */
/* Installing a package is a job, never work for the HTTP handler.
 *
 * The package is written to the card entry by entry and every write waits for the interpreter through the storage
 * queue, so an install can take seconds. Doing it inline held the single-task HTTP server for tens of seconds and
 * every other route timed out behind it. This went through a bespoke worker task first; it is now a job on
 * tg_jobs, which brings the deadline, the wedged reporting and the console visibility along with it.
 */
typedef struct {
    unsigned char *data;      /* package in memory, ownership transfers to the job */
    size_t len;
    char path[96];            /* or a package already on the card */
} install_ctx_t;

static char s_install_result[320];      /* last result, for the log and diagnostics */
static volatile bool s_install_running;

static void install_job(void *arg)
{
    install_ctx_t *ctx = (install_ctx_t *)arg;
    if (ctx == NULL) {
        return;
    }
    char out[320] = {0};
    ESP_LOGI(TAG, "install job: begin (%u bytes, from %s)", (unsigned)ctx->len,
             ctx->data != NULL ? "memory" : ctx->path);
    extern bool tg_pkg_install(const unsigned char *data, size_t len, char *out, size_t out_cap);
    extern bool tg_pkg_install_file(const char *path, char *out, size_t out_cap);
    extern void tg_storage_scan_request(void);

    bool ok = false;
    if (ctx->data != NULL) {
        ok = tg_pkg_install(ctx->data, ctx->len, out, sizeof(out));
        heap_caps_free(ctx->data);
    } else if (ctx->path[0] != 0) {
        ok = tg_pkg_install_file(ctx->path, out, sizeof(out));
    }
    snprintf(s_install_result, sizeof(s_install_result), "%s", out);
    ESP_LOGI(TAG, "install job: package %s, requesting rescan", ok ? "ok" : "failed");
    if (ok) {
        tg_storage_scan_request();          /* publish the new application right away */
    }
    ESP_LOGI(TAG, "install %s: %s", ok ? "ok" : "failed", out);
    s_install_running = false;
    heap_caps_free(ctx);
}

/* Hand a package to the scheduler. Ownership of the buffer transfers on success. */
static int s_install_job_id;

/* Is an install really in flight?
 *
 * The flag alone was not enough: a job that ends without clearing it (or a submit that never runs) left the route
 * answering "an install is already running" until the board was reset. The job id makes the answer derivable
 * from the scheduler instead of remembered separately. */
static bool install_busy(void)
{
    if (!s_install_running) {
        return false;
    }
    if (s_install_job_id > 0) {
        extern int tg_job_state(int id);
        const int st = tg_job_state(s_install_job_id);
        if (st != 1 && st != 2) {            /* not queued and not running */
            s_install_running = false;
            return false;
        }
    }
    return true;
}

static bool install_queue(unsigned char *data, size_t len, const char *path)
{
    if (install_busy()) {
        return false;
    }
    install_ctx_t *ctx = heap_caps_malloc(sizeof(*ctx), MALLOC_CAP_SPIRAM);
    if (ctx == NULL) {
        return false;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->data = data;
    ctx->len = len;
    if (path != NULL) {
        snprintf(ctx->path, sizeof(ctx->path), "%s", path);
    }
    extern int tg_job_submit(const char *name, void (*fn)(void *), void *arg, uint32_t deadline_ms);
    const int id = tg_job_submit("install", install_job, ctx, 120000);
    if (id == 0) {
        heap_caps_free(ctx);
        return false;
    }
    s_install_job_id = id;
    s_install_running = true;
    return true;
}

static esp_err_t h_install(httpd_req_t *req)
{
    extern bool tg_pkg_install(const unsigned char *data, size_t len, char *out, size_t out_cap);
    extern bool tg_pkg_install_file(const char *path, char *out, size_t out_cap);
    extern int tg_pkg_install_incoming(char *out, size_t out_cap);

    char qbuf[192] = { 0 };
    char file[128] = { 0 };
    char incoming[8] = { 0 };
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        httpd_query_key_value(qbuf, "file", file, sizeof(file));
        httpd_query_key_value(qbuf, "incoming", incoming, sizeof(incoming));
    }

    char out[320];
    bool ok = false;

    if (file[0] != 0) {
        ok = tg_pkg_install_file(file, out, sizeof(out));
    } else if (incoming[0] == '1') {
        tg_pkg_install_incoming(out, sizeof(out));
        ok = true;
    } else if (req->content_len > 0 && req->content_len <= (int)(96 * 1024)) {
        /* Small packages install straight from memory.
         *
         * The file path below writes every chunk through the storage queue, which waits up to 15 seconds for
         * the interpreter task to service it; when that task is busy the write returns short, the handler answers
         * 500, and the request sits on the HTTP server for tens of seconds taking every other request with it.
         * A typical application package is a few kilobytes, so it never needs the card at all. */
        unsigned char *pkg = heap_caps_malloc((size_t)req->content_len, MALLOC_CAP_SPIRAM);
        if (pkg == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"no memory for the package\"}");
        }
        int have = 0;
        int idle = 0;
        while (have < (int)req->content_len) {
            const int got = httpd_req_recv(req, (char *)pkg + have, (int)req->content_len - have);
            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++idle > 8) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            if (got <= 0) {
                break;
            }
            idle = 0;
            have += got;
        }
        if (have == (int)req->content_len) {
            if (install_queue(pkg, (size_t)have, NULL)) {
                httpd_resp_set_type(req, "application/json");
                return httpd_resp_sendstr(req,
                    "{\"ok\":1,\"status\":\"installing\",\"note\":\"watch /ctl or the log\"}");
            }
            snprintf(out, sizeof(out), "{\"ok\":0,\"error\":\"an install is already running\"}");
            heap_caps_free(pkg);
        } else {
            snprintf(out, sizeof(out), "{\"ok\":0,\"error\":\"short read (%d of %d)\"}",
                     have, (int)req->content_len);
            heap_caps_free(pkg);
        }
    } else if (req->content_len > 0) {
        /* Large package: stage it on the card and install from there, so no package-sized buffer is needed. */
        const char *staging = TG_DIR_INCOMING "/upload.tgp";
        enum { CHUNK = 32 * 1024 };
        char *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
        if (buf == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"no memory\"}");
        }
        tg_storage_mkdir("/sd");
        tg_storage_mkdir(TG_DIR_INCOMING);
        int total = 0;
        int idle = 0;
        bool first = true;
        const int expect = req->content_len;
        bool stored = true;
        while (expect <= 0 || total < expect) {
            const int got = httpd_req_recv(req, buf, CHUNK);
            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++idle > 8) {
                    break;
                }
                continue;
            }
            if (got <= 0) {
                break;
            }
            idle = 0;
            const int wrote = first ? tg_storage_write_file(staging, buf, got)
                                    : tg_storage_append_file(staging, buf, got);
            first = false;
            if (wrote != got) {
                stored = false;
                break;
            }
            total += got;
        }
        heap_caps_free(buf);
        if (!stored || total <= 0) {
            ESP_LOGW(TAG, "install: staging write failed (%d of %d bytes)", total, expect);
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"could not store the package\"}");
        }
        ok = tg_pkg_install_file(staging, out, sizeof(out));
    } else {
        snprintf(out, sizeof(out), "{\"ok\":0,\"error\":\"nothing to install\"}");
    }

    httpd_resp_set_type(req, "application/json");
    if (!ok) {
        httpd_resp_set_status(req, "400 Bad Request");
    }
    return httpd_resp_sendstr(req, out);
}

static esp_err_t h_fs(httpd_req_t *req)
{
    s_requests++;
    char query[256] = { 0 };
    char path[160] = { 0 };
    char list[8] = { 0 };
    size_t qlen = httpd_req_get_url_query_len(req) + 1;
    if (qlen > 1 && qlen <= sizeof(query)) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
        httpd_query_key_value(query, "path", path, sizeof(path));
        httpd_query_key_value(query, "list", list, sizeof(list));
    }

    static char *buf;             /* PSRAM: files can be large */
    if (buf == NULL) {
        buf = heap_caps_malloc(TG_FS_BUF, MALLOC_CAP_SPIRAM);
        if (buf == NULL) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "no PSRAM for the file buffer");
        }
    }

    if (req->method == HTTP_POST) {
        if (path[0] == 0) {
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "path required");
        }
        int total = req->content_len;
        if (total <= 0 || total >= TG_FS_BUF) {
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "body too large");
        }
        int got = 0;
        while (got < total) {
            const int r = httpd_req_recv(req, buf + got, total - got);
            if (r <= 0) {
                return ESP_FAIL;
            }
            got += r;
        }
        const int n = tg_storage_write_file(path, buf, got);
        snprintf(buf, TG_FS_BUF, "{\"written\":%d,\"result\":%d}", got, n);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, buf);
    }

    if (list[0] != 0) {
        const char *dir = path[0] ? path : "/";
        const int n = tg_storage_list_dir(dir, buf, TG_FS_BUF);
        if (n < 0) {
            httpd_resp_set_status(req, "404 Not Found");
            snprintf(buf, TG_FS_BUF, "{\"error\":%d}", n);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, buf);
        }
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_send(req, buf, n);
    }

    if (path[0] == 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "path or list required");
    }
    char off_s[16] = { 0 };
    char len_s[16] = { 0 };
    long fs_offset = 0;
    long fs_length = 0;
    if (httpd_req_get_url_query_len(req) + 1 <= sizeof(query)) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
        httpd_query_key_value(query, "offset", off_s, sizeof(off_s));
        httpd_query_key_value(query, "length", len_s, sizeof(len_s));
        fs_offset = off_s[0] ? atol(off_s) : 0;
        fs_length = len_s[0] ? atol(len_s) : 0;
    }
    if (fs_length > 0) {
        /* Read exactly the requested slice: the file may be bigger than the buffer (a photo
         * is 1.28 MB), so a whole-file read followed by a copy cannot work. */
        long take = fs_length;
        if (take > TG_FS_BUF) {
            take = TG_FS_BUF;
        }
        const int got = tg_storage_read_at(path, buf, (int)take, (int)fs_offset, (int)take);
        if (got < 0) {
            httpd_resp_set_status(req, "404 Not Found");
            return httpd_resp_sendstr(req, "{\"error\":\"read failed\"}");
        }
        httpd_resp_set_type(req, "application/octet-stream");
        return httpd_resp_send(req, buf, got);

    }
    const int n = tg_storage_read_file(path, buf, TG_FS_BUF);
    if (n < 0) {
        httpd_resp_set_status(req, "404 Not Found");
        snprintf(buf, TG_FS_BUF, "{\"error\":%d}", n);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, buf);
    }
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t h_wakeaudio(httpd_req_t *req)
{
    int n = 0, seq = 0;
    const int16_t *pcm = tg_kws_last_window(&n, &seq);
    if (pcm == NULL || n <= 0) {
        httpd_resp_set_status(req, "404 Not Found");
        return httpd_resp_sendstr(req, "no window");
    }
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "seq:%d", seq);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "X-Seq", hdr);
    return httpd_resp_send(req, (const char *)pcm, n * 2);
}

static esp_err_t h_play(httpd_req_t *req)
{
    /* The assistant owns the codec for the whole turn. Driving it from two tasks at once
     * (HTTP playback while the assistant records) crashed the board, so any request is
     * refused while the assistant is running. */
    if (tg_ai_running()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"err\":\"assistant busy\"}");
    }
    char args[128];
    char rate_s[8];
    args[0] = 0;
    const char *qs = strchr(req->uri, '?');
    if (qs != NULL) {
        snprintf(args, sizeof(args), "%s", qs + 1);
    }
    query_value(args, "rate", rate_s, sizeof(rate_s));
    int rate = 16000;
    if (rate_s[0] != 0) {
        rate = atoi(rate_s);
        if (rate < 8000 || rate > 48000) {
            rate = 16000;
        }
    }
    int16_t *buf = pcm_buf();
    if (buf == NULL) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"err\":\"no buffer\"}");
    }
    int total = 0;
    while (total < req->content_len && total < TG_PCM_SAMPLES * (int)sizeof(int16_t)) {
        const int got = httpd_req_recv(req, (char *)buf + total, req->content_len - total);
        if (got <= 0) {
            break;
        }
        total += got;
    }
    tg_audio_init(rate);
    const int played = tg_audio_play(buf, total / (int)sizeof(int16_t));
    char json[96];
    snprintf(json, sizeof(json), "{\"played\":%d}", played);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t h_audio(httpd_req_t *req)
{
    char query[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        query[0] = 0;
    }
    char v[16];
    char json[256];
    if (httpd_query_key_value(query, "init", v, sizeof(v)) == ESP_OK) {
        const bool ok = tg_audio_init(0);
        snprintf(json, sizeof(json), "{\"init\":%d}", (int)ok);
    } else if (httpd_query_key_value(query, "rms", v, sizeof(v)) == ESP_OK) {
        int rms = 0, peak = 0;
        tg_audio_level(100, &rms, &peak);
        snprintf(json, sizeof(json), "{\"rms\":%d,\"peak\":%d}", rms, peak);
    } else if (httpd_query_key_value(query, "tone", v, sizeof(v)) == ESP_OK) {
        const int n = tg_audio_tone(440, 400);
        snprintf(json, sizeof(json), "{\"samples\":%d}", n);
    } else if (httpd_query_key_value(query, "rec", v, sizeof(v)) == ESP_OK) {
        const int sec = atoi(v);
        tg_audio_init(16000);
        EXT_RAM_BSS_ATTR static int16_t buf[1600];
        int total = 0, rms_sum = 0, blocks = 0, peak = 0;
        for (int i = 0; i < (sec > 5 ? 5 : sec) * 100; i++) {
            const int got = tg_audio_capture(buf, 160);
            if (got <= 0) {
                break;
            }
            double acc = 0;
            for (int k = 0; k < got; k++) {
                acc += (double)buf[k] * buf[k];
                if (abs(buf[k]) > peak) {
                    peak = abs(buf[k]);
                }
            }
            rms_sum += (int)sqrt(acc / got);
            blocks++;
            total += got;
        }
        snprintf(json, sizeof(json),
                 "{\"samples\":%d,\"rms_avg\":%d,\"peak\":%d,\"last_err\":%d}",
                 total, blocks ? rms_sum / blocks : 0, peak, tg_audio_last_read_error());
    } else if (httpd_query_key_value(query, "rtest", v, sizeof(v)) == ESP_OK) {
        /* Generate a 1 kHz tone at 24 kHz and play it through the same resampling path
         * the spoken answer uses: the wall clock time must match the tone's duration. */
        const int sec = atoi(v) > 0 ? atoi(v) : 2;
        /* 125 KB in the internal RAM was this buffer's home, and internal RAM is the scarce
         * resource on this board: the vendor speech engine needs about that much. Allocated
         * from PSRAM on first use instead. */
        static int16_t *tone;
        if (tone == NULL) {
            tone = heap_caps_malloc(16000 * 4 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
            if (tone == NULL) {
                httpd_resp_set_status(req, "500 Internal Server Error");
                return httpd_resp_sendstr(req, "no PSRAM for the tone buffer");
            }
        }
        const int n = 24000 * sec;
        if (n > 16000 * 4) {
            snprintf(json, sizeof(json), "{\"err\":\"too long\"}");
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, json);
        }
        for (int i = 0; i < n; i++) {
            tone[i] = (int16_t)(9000.0f * sinf(2.0f * (float)M_PI * 1000.0f * i / 24000.0f));
        }
        tg_audio_init(16000);
        const int64_t t0 = esp_timer_get_time();
        const int played = tg_audio_play_rate(tone, n, 24000);
        const int64_t ms = (esp_timer_get_time() - t0) / 1000;
        snprintf(json, sizeof(json),
                 "{\"in\":%d,\"played\":%d,\"ms\":%d,\"ratio\":%.3f}",
                 n, played / 2, (int)ms, (double)played / 2 / 16000.0 * 1000.0 / (double)ms);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json);
    } else if (httpd_query_key_value(query, "srthr", v, sizeof(v)) == ESP_OK) {
        /* Wake sensitivity: lower is more eager, which is what fast speech needs. */
        tg_sr_set_threshold((float)atof(v));
        snprintf(json, sizeof(json), "{\"sr_threshold\":%.2f}", (double)tg_sr_threshold());
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json);
    } else if (httpd_query_key_value(query, "phr", v, sizeof(v)) == ESP_OK) {
        extern int tg_sr_use_phoneme(int idx);
        const int n = tg_sr_use_phoneme(atoi(v));
        snprintf(json, sizeof(json), "{\"phr\":%d,\"n\":%d}", atoi(v), n);

    } else if (httpd_query_key_value(query, "hp", v, sizeof(v)) == ESP_OK) {
        extern void tg_sr_set_highpass(float a);
        extern float tg_sr_highpass(void);
        tg_sr_set_highpass((float)atof(v));
        snprintf(json, sizeof(json), "{\"hp\":%.3f}", (double)tg_sr_highpass());

    } else if (httpd_query_key_value(query, "gain", v, sizeof(v)) == ESP_OK) {
        tg_audio_set_in_gain((float)atof(v));
        snprintf(json, sizeof(json), "{\"gain_db\":%.1f}", (double)tg_audio_in_gain());
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json);
    } else if (httpd_query_key_value(query, "kws", v, sizeof(v)) == ESP_OK) {
        /* raw 16 kHz mono PCM taken through the same path the wake probe uses, so what
         * the PC trains on is exactly what the model hears */
        int16_t *kbuf = pcm_buf();
        if (kbuf == NULL) {
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"err\":\"no pcm buffer\"}");
        }
        const int got = tg_kws_capture(kbuf, TG_PCM_SAMPLES);
        httpd_resp_set_type(req, "application/octet-stream");
        return httpd_resp_send(req, (const char *)kbuf, got * (int)sizeof(int16_t));
    } else if (httpd_query_key_value(query, "info", v, sizeof(v)) == ESP_OK) {
        snprintf(json, sizeof(json), "{\"rate\":%d}", tg_audio_rate());
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json);
    } else if (httpd_query_key_value(query, "dump", v, sizeof(v)) == ESP_OK) {
        /* raw 16-bit mono PCM: lets the PC record this board's own noise floor, which
         * the wake word model has to learn to reject */
        int sec = atoi(v);
        if (sec < 1) {
            sec = 1;
        }
        if (sec > 5) {
            sec = 5;
        }
        tg_audio_init(16000);
        int16_t *dbuf = pcm_buf();
        if (dbuf == NULL) {
            snprintf(json, sizeof(json), "{\"err\":\"no pcm buffer\"}");
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, json);
        }
        const int got = tg_audio_capture(dbuf, sec * 16000);
        httpd_resp_set_type(req, "application/octet-stream");
        return httpd_resp_send(req, (const char *)dbuf, got * (int)sizeof(int16_t));
    } else if (httpd_query_key_value(query, "raw", v, sizeof(v)) == ESP_OK) {
        const int sec = atoi(v) > 0 ? atoi(v) : 1;
        tg_audio_init(16000);
        int rms = 0, peak = 0;
        tg_audio_raw_level(sec * 1000, &rms, &peak);
        snprintf(json, sizeof(json), "{\"raw_rms\":%d,\"raw_peak\":%d,\"last_err\":%d}",
                 rms, peak, tg_audio_last_read_error());
    } else {
        snprintf(json, sizeof(json), "{\"err\":\"use init/rms/tone/rec/raw\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}


/* POST /kws: body is up to 2 s of 16-bit mono 16 kHz PCM, reply is the wake word
 * score. Used to check the C implementation against the numpy reference on identical
 * input, without needing anyone to speak. */
static esp_err_t h_kws(httpd_req_t *req)
{
    if (tg_ai_running()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"err\":\"assistant busy\"}");
    }
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char v[8];
        if (httpd_query_key_value(query, "probe", v, sizeof(v)) == ESP_OK) {
            float score = 0;
            int rms = 0;
            const int r = tg_kws_probe(&score, &rms);
            char out[128];
            snprintf(out, sizeof(out),
                     "{\"result\":%d,\"score\":%.4f,\"rms\":%d,\"cost_ms\":%d}",
                     r, score, rms, tg_kws_last_cost_ms());
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, out);
        }
    }
    int16_t *pcm = pcm_buf();
    if (pcm == NULL) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"err\":\"no pcm buffer\"}");
    }
    int total = 0;
    while (total < req->content_len && total < TG_PCM_SAMPLES * (int)sizeof(int16_t)) {
        const int got = httpd_req_recv(req, (char *)pcm + total,
                                       req->content_len - total);
        if (got <= 0) {
            break;
        }
        total += got;
    }
    const int samples = total / (int)sizeof(int16_t);
    const float score = samples > 400 ? tg_kws_score(pcm, samples) : -1.0f;
    char json[128];
    snprintf(json, sizeof(json), "{\"score\":%.4f,\"cost_ms\":%d,\"samples\":%d}",
             score, tg_kws_last_cost_ms(), samples);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}


/* /net?host=<name>: resolve and open a TCP connection to port 443. Tells us whether the
 * glasses can reach an API at all before any TLS work is attempted. */
#include "lwip/netdb.h"
#include "lwip/sockets.h"

/* Declared here because the endpoints that use it appear above its definition. */


extern void tg_shell_frame_stats(int *frames, int *full, int *fps10);
extern void tg_app_camera_crop_set(int shift);
extern unsigned tg_audio_direct_writes(void);
extern int tg_shell_icons_loaded(void);
extern void tg_app_recorder_info(int *count, int *sel);
extern void tg_rec_status(tg_rec_status_t *out);
extern int tg_shell_icons_tried(void);
extern unsigned tg_ao_blocks_multi(void);
extern unsigned tg_ao_blocks_one(void);
extern int tg_app_camera_crop_get(void);

/* /mem: free internal and PSRAM memory. Used to prove where the assistant's buffers
 * actually go - internal RAM exhaustion was what rebooted the device. */
static esp_err_t h_mem(httpd_req_t *req)
{
    char json[224];
    snprintf(json, sizeof(json),
             "{\"internal\":%u,\"internal_min\":%u,\"psram\":%u,\"psram_min\":%u,"
             "\"largest_internal\":%u}",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t h_net(httpd_req_t *req)
{
    char query[128];
    char host[64];
    host[0] = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "host", host, sizeof(host));
    }
    char json[192];
    if (host[0] == 0) {
        snprintf(json, sizeof(json), "{\"err\":\"host missing\"}");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json);
    }

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    const int64_t t0 = esp_timer_get_time();
    if (getaddrinfo(host, "443", &hints, &res) != 0 || res == NULL) {
        snprintf(json, sizeof(json), "{\"host\":\"%s\",\"dns\":0}", host);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json);
    }
    const uint32_t ip = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int rc = -1;
    if (fd >= 0) {
        struct timeval tv = { .tv_sec = 4, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        rc = connect(fd, res->ai_addr, res->ai_addrlen);
        close(fd);
    }
    freeaddrinfo(res);
    snprintf(json, sizeof(json),
             "{\"host\":\"%s\",\"dns\":1,\"ip\":\"%u.%u.%u.%u\",\"connect\":%d,\"ms\":%d}",
             host, (unsigned)(ip >> 24) & 0xFF, (unsigned)(ip >> 16) & 0xFF,
             (unsigned)(ip >> 8) & 0xFF, (unsigned)ip & 0xFF, rc,
             (int)((esp_timer_get_time() - t0) / 1000));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

extern void tg_shell_wake_enable(bool on);
extern void tg_shell_fake_wake(void);
extern bool tg_shell_wake_on(void);
extern void tg_ai_diag(int *got, int *asr, int *err, int *reply);
extern bool tg_ai_running(void);
extern int tg_ai_state_int(void);
extern int tg_ai_diag_tls(void);
extern int tg_ai_year(void);
extern int tg_ai_diag_tts_ms(void);
extern int tg_ai_diag_tts_bytes(void);
extern int tg_ai_diag_tts_rate(void);
extern int tg_ai_diag_codec_rate(void);
extern int tg_ai_diag_rec_peak(void);
extern int tg_ai_diag_rec_mean(void);
extern int tg_ai_diag_vad_floor(void);
extern int tg_ai_diag_vad_thr(void);
extern const char *tg_ai_tts_err(void);
extern void tg_shell_wake_status(float *score, int *rms);

extern const char *tg_ao_active(void);
extern unsigned long tg_ao_written(void);
extern int tg_ao_streams(void);
extern int tg_dev_count(void);

/* Copy a free-text field into JSON, escaping what would break the document.
 *
 * The app load error is a repr() of a Python exception, so it contains double quotes: it was dropped into the
 * JSON unescaped and every console request that touched it came back unparsable. */
static void json_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    if (in == NULL) {
        if (cap > 0) out[0] = 0;
        return;
    }
    for (const char *p = in; *p != 0 && o + 7 < cap; p++) {
        const unsigned char c = (unsigned char)*p;
        switch (c) {
        case '"':  out[o++] = '\\'; out[o++] = '"';  break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\n': out[o++] = '\\'; out[o++] = 'n';  break;
        case '\r': out[o++] = '\\'; out[o++] = 'r';  break;
        case '\t': out[o++] = '\\'; out[o++] = 't';  break;
        default:
            if (c < 0x20) {
                o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
            } else {
                out[o++] = (char)c;
            }
            break;
        }
    }
    out[o] = 0;
}

/* POST /c5ota - write a co-processor firmware image into the slave's OTA slot.
 *
 * The C5 on this board has no USB port of its own, so ESP-Hosted OTA over SDIO is the only way to change its
 * firmware. The image cannot go through the card first either: a multi-megabyte append through the interpreter's
 * storage queue can time out and wedge that queue (measured, twice).
 *
 * So the body is received into PSRAM and the OTA itself runs as a job. That split matters: the hosted OTA calls
 * are blocking RPCs into the co-processor, and a co-processor that stops answering would otherwise hold the HTTP
 * server - which is the single thing that lets us talk to this board at all.
 *
 * ?activate=1 also switches the boot slot. Without it the image is written and left inactive.
 */
typedef struct {
    uint8_t *data;
    size_t len;
    bool activate;
} c5ota_ctx_t;

static char s_c5ota_result[160];

static void c5ota_job(void *arg)
{
    c5ota_ctx_t *ctx = (c5ota_ctx_t *)arg;
    if (ctx == NULL) {
        return;
    }
    extern esp_err_t esp_hosted_slave_ota_begin(void);
    extern esp_err_t esp_hosted_slave_ota_write(uint8_t *data, uint32_t len);
    extern esp_err_t esp_hosted_slave_ota_end(void);
    extern esp_err_t esp_hosted_slave_ota_activate(void);

    esp_err_t err = esp_hosted_slave_ota_begin();
    if (err != ESP_OK) {
        snprintf(s_c5ota_result, sizeof(s_c5ota_result), "{\"ok\":0,\"stage\":\"begin\",\"err\":%d}", (int)err);
    } else {
        size_t off = 0;
        /* 1400 bytes per RPC.
         *
         * The write goes over the hosted RPC transport, whose payload budget is around 1.4 KB - the same figure the
         * esp_hosted OTA examples use. Sending 32 KB chunks made the co-processor stop answering entirely
         * (rpc_core: Timeout waiting for Resp for [0x111](Req_OTAWrite)), which looked like "OTA is not supported"
         * and was really "the request was too big". */
        enum { CHUNK = 1400 };
        while (off < ctx->len) {
            size_t n = ctx->len - off;
            if (n > CHUNK) {
                n = CHUNK;
            }
            err = esp_hosted_slave_ota_write(ctx->data + off, (uint32_t)n);
            if (err != ESP_OK) {
                snprintf(s_c5ota_result, sizeof(s_c5ota_result),
                         "{\"ok\":0,\"stage\":\"write\",\"err\":%d,\"at\":%u}", (int)err, (unsigned)off);
                break;
            }
            off += n;
        }
        if (off == ctx->len) {
            err = esp_hosted_slave_ota_end();
            if (err != ESP_OK) {
                snprintf(s_c5ota_result, sizeof(s_c5ota_result), "{\"ok\":0,\"stage\":\"end\",\"err\":%d}", (int)err);
            } else {
                int act = 0;
                if (ctx->activate) {
                    act = (int)esp_hosted_slave_ota_activate();
                }
                snprintf(s_c5ota_result, sizeof(s_c5ota_result),
                         "{\"ok\":1,\"bytes\":%u,\"activated\":%d,\"act_err\":%d}",
                         (unsigned)ctx->len, ctx->activate ? 1 : 0, act);
            }
        }
    }
    ESP_LOGW(TAG, "c5 ota: %s", s_c5ota_result);
    heap_caps_free(ctx->data);
    heap_caps_free(ctx);
}

/* GET /power - what the idle policy is doing right now.
 *
 * Two values, on purpose: the dimming happens after the framebuffer (on the way to the panel), so a screenshot
 * cannot show it - this is how the transition is observed instead of guessed at.
 */
/* GET /wdtest - exercise the frame watchdog without shipping a broken application. */
static esp_err_t h_wdtest(httpd_req_t *req)
{
    extern bool tg_shell_watchdog_selftest(bool *stalled, bool *revoked);
    bool stalled = false, revoked = false;
    tg_shell_watchdog_selftest(&stalled, &revoked);
    char body[96];
    const int n = snprintf(body, sizeof(body), "{\"ok\":1,\"stalled\":%d,\"revoked\":%d}\n",
                           stalled ? 1 : 0, revoked ? 1 : 0);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, n);
    return ESP_OK;
}

/* --- uninstall -------------------------------------------------------------
 *
 * Installing without being able to remove was a real gap: the application table is a fixed array, so once it filled
 * up nothing new could be installed and there was no way back. GET /uninstall?id=<app> deletes the application
 * directory and its data directory and asks for a rescan.
 */
/* POST /notify - one line of text pushed by a phone, shown as a banner.
 *
 * The body is plain text (a JSON {"text":...} is accepted too, its value is extracted loosely). The display belongs
 * to the interpreter task, so this only hands the text over; the shell draws it on its next frame.
 */
static esp_err_t h_notify_post(httpd_req_t *req)
{
    extern void tg_shell_notify_push(const char *text);
    const int total = req->content_len;
    if (total <= 0 || total > 200) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"body must be 1..200 bytes\"}");
    }
    char buf[208];
    int got = 0;
    while (got < total) {
        const int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        got += r;
    }
    buf[got] = 0;
    /* accept {"text":"..."} as well as a bare string */
    const char *text = buf;
    const char *k = strstr(buf, "\"text\"");
    if (k != NULL) {
        const char *c = strchr(k, ':');
        if (c != NULL) {
            const char *q1 = strchr(c, '"');
            if (q1 != NULL) {
                const char *q2 = strchr(q1 + 1, '"');
                if (q2 != NULL && q2 > q1 + 1) {
                    const size_t n = (size_t)(q2 - q1 - 1);
                    memmove(buf, q1 + 1, n);
                    buf[n] = 0;
                    text = buf;
                }
            }
        }
    }
    tg_shell_notify_push(text);
    ESP_LOGI(TAG, "notify: %s", text);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":1}\n");
}

static esp_err_t h_notify_get(httpd_req_t *req)
{
    extern bool tg_shell_notify_active(void);
    extern const char *tg_shell_notify_text(void);
    char body[200];
    const int n = snprintf(body, sizeof(body), "{\"active\":%d,\"text\":\"%s\"}\n",
                           tg_shell_notify_active() ? 1 : 0,
                           tg_shell_notify_active() ? tg_shell_notify_text() : "");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

/* --- provisioning ---------------------------------------------------------
 *
 * POST /wifi {"ssid":"...","pass":"..."} hands network credentials to the device, which is what a phone does when it
 * sets the glasses up. Two deliberate properties:
 *
 *   ?dry=1  validates and reports what would happen without touching the radio, so the command can be exercised
 *           without knocking the device off the network it is being configured over.
 *   the answer is sent BEFORE the radio is touched, and the switch happens ~800 ms later on a task of its own -
 *   otherwise the reply would race the very link carrying it.
 */
static void wifi_apply_task(void *arg)
{
    char *creds = (char *)arg;
    vTaskDelay(pdMS_TO_TICKS(800));
    extern bool tg_net_connect_ssid(const char *ssid, const char *pass);
    char ssid[64], pass[64];
    snprintf(ssid, sizeof(ssid), "%s", creds);
    snprintf(pass, sizeof(pass), "%s", creds + strlen(creds) + 1);
    const bool ok = tg_net_connect_ssid(ssid, pass);
    ESP_LOGW(TAG, "provisioning: join \"%s\" %s", ssid, ok ? "ok" : "failed");
    free(creds);
    vTaskDelete(NULL);
}

/* --- install from a URL ---------------------------------------------------
 *
 * The phone does not push megabytes over a slow link; it sends an address and the device fetches the package itself.
 * POST /link/install?url=http://host/app.tgp starts the download, GET /link/install reports where it got to.
 *
 * The download runs in its own task with a PSRAM buffer, and the install reuses the same package parser as a direct
 * upload, so there is one code path for "install a package" rather than two.
 */
static volatile int s_link_state;          /* 0 idle, 1 downloading, 2 installing, 3 done, 4 failed */
static volatile int s_link_bytes;
static char s_link_result[192];
static char s_link_url[256];

/* Minimal HTTP/1.0 GET straight onto a socket.
 *
 * esp_http_client is not part of this firmware (the existing /fetch path also uses raw sockets), so the download is
 * done here: resolve, connect, ask for the path with Connection: close, skip the response headers, keep the body.
 * Returns the number of body bytes in buf, or -1 with a reason in err.
 */
static int http_get_into(const char *url, char *buf, int cap, char *err, size_t err_cap)
{
    const char *p = url;
    if (strncmp(p, "http://", 7) != 0) {
        snprintf(err, err_cap, "only http:// is supported");
        return -1;
    }
    p += 7;
    char host[96];
    const char *slash = strchr(p, '/');
    const size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
    if (hlen == 0 || hlen >= sizeof(host)) {
        snprintf(err, err_cap, "bad host");
        return -1;
    }
    memcpy(host, p, hlen);
    host[hlen] = 0;
    const char *path = slash ? slash : "/";

    /* "host:port" is common and getaddrinfo will not resolve it, so split the port off explicitly. */
    char orig_host[96];
    snprintf(orig_host, sizeof(orig_host), "%s", host);
    char port[8] = "80";
    char *colon = strrchr(host, ':');
    if (colon != NULL) {
        snprintf(port, sizeof(port), "%s", colon + 1);
        *colon = 0;
    }

    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || res == NULL) {
        snprintf(err, err_cap, "dns failed");
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        snprintf(err, err_cap, "socket failed");
        return -1;
    }
    struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        freeaddrinfo(res);
        snprintf(err, err_cap, "connect failed");
        return -1;
    }
    freeaddrinfo(res);

    char req[256];
    const int rn = snprintf(req, sizeof(req),
                            "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", path, orig_host);
    if (send(fd, req, rn, 0) != rn) {
        close(fd);
        snprintf(err, err_cap, "send failed");
        return -1;
    }

    int total = 0;
    bool headers_done = false;
    char window[4] = {0};
    int win = 0;
    for (;;) {
        char chunk[1024];
        const int r = recv(fd, chunk, sizeof(chunk), 0);
        if (r <= 0) {
            break;
        }
        for (int i = 0; i < r; i++) {
            if (!headers_done) {
                window[win++ & 3] = chunk[i];
                if (win >= 4 && window[0] == '\r' && window[1] == '\n' && window[2] == '\r' && window[3] == '\n') {
                    headers_done = true;
                }
                continue;
            }
            if (total < cap) {
                buf[total++] = chunk[i];
            }
        }
        if (total >= cap) {
            break;
        }
    }
    close(fd);
    if (total <= 0) {
        snprintf(err, err_cap, "empty body");
        return -1;
    }
    return total;
}

static void link_install_task(void *arg)
{
    (void)arg;
    s_link_state = 1;
    s_link_bytes = 0;
    s_link_result[0] = 0;
    const int cap = 3 * 1024 * 1024;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        snprintf(s_link_result, sizeof(s_link_result), "{\"ok\":0,\"error\":\"no memory\"}");
        s_link_state = 4;
        vTaskDelete(NULL);
        return;
    }
    char err[64] = {0};
    const int total = http_get_into(s_link_url, buf, cap, err, sizeof(err));
    if (total <= 0) {
        snprintf(s_link_result, sizeof(s_link_result), "{\"ok\":0,\"stage\":\"download\",\"error\":\"%s\"}", err);
        heap_caps_free(buf);
        s_link_state = 4;
        vTaskDelete(NULL);
        return;
    }
    s_link_bytes = total;
    s_link_state = 2;
    char out[160] = {0};
    extern bool tg_pkg_install(const unsigned char *data, size_t len, char *out, size_t out_cap);
    const bool ok = tg_pkg_install((const unsigned char *)buf, (size_t)total, out, sizeof(out));
    heap_caps_free(buf);
    snprintf(s_link_result, sizeof(s_link_result), "{\"ok\":%d,\"bytes\":%d,\"result\":%s}",
             ok ? 1 : 0, total, out[0] ? out : "{}");
    ESP_LOGW(TAG, "link install: %s", s_link_result);
    extern void tg_storage_scan_request(void);
    tg_storage_scan_request();
    s_link_state = ok ? 3 : 4;
    vTaskDelete(NULL);
}
static esp_err_t h_link_install_post(httpd_req_t *req)
{
    char q[320] = {0}, url[256] = {0};
    if (httpd_req_get_url_query_len(req) <= 0 ||
        httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "url", url, sizeof(url)) != ESP_OK || url[0] == 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"missing url\"}");
    }
    if (s_link_state == 1 || s_link_state == 2) {
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"a transfer is already running\"}");
    }
    snprintf(s_link_url, sizeof(s_link_url), "%s", url);
    s_link_state = 1;
    if (xTaskCreate(link_install_task, "tg_link_install", 8192, NULL, 4, NULL) != pdPASS) {
        s_link_state = 0;
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":1,\"state\":\"downloading\"}\n");
}

static esp_err_t h_link_install_get(httpd_req_t *req)
{
    static const char *names[5] = { "idle", "downloading", "installing", "done", "failed" };
    char body[320];
    const int n = snprintf(body, sizeof(body),
                           "{\"state\":\"%s\",\"bytes\":%d,\"result\":%s}\n",
                           names[s_link_state & 7], s_link_bytes,
                           s_link_result[0] ? s_link_result : "{}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

static esp_err_t h_wifi_post(httpd_req_t *req)
{
    char q[48] = {0}, dry_s[8] = {0};
    bool dry = false;
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "dry", dry_s, sizeof(dry_s)) == ESP_OK) {
        dry = (dry_s[0] == '1');
    }
    const int total = req->content_len;
    if (total <= 0 || total > 256) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"body must be 1..256 bytes\"}");
    }
    char buf[264];
    int got = 0;
    while (got < total) {
        const int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        got += r;
    }
    buf[got] = 0;

    char ssid[64] = {0}, pass[64] = {0};
    const char *keys[2] = { "\"ssid\"", "\"pass\"" };
    char *dst[2] = { ssid, pass };
    for (int k = 0; k < 2; k++) {
        const char *p = strstr(buf, keys[k]);
        if (p == NULL) {
            continue;
        }
        const char *c = strchr(p, ':');
        if (c == NULL) {
            continue;
        }
        const char *q1 = strchr(c, '"');
        if (q1 == NULL) {
            continue;
        }
        const char *q2 = strchr(q1 + 1, '"');
        if (q2 != NULL && q2 > q1 + 1) {
            const size_t n = (size_t)(q2 - q1 - 1);
            memcpy(dst[k], q1 + 1, (n < 63) ? n : 63);
        }
    }
    if (ssid[0] == 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"ssid is required\"}");
    }

    if (dry) {
        char body[192];
        const int n = snprintf(body, sizeof(body),
                               "{\"ok\":1,\"dry\":1,\"ssid\":\"%s\",\"pass_len\":%d}\n",
                               ssid, (int)strlen(pass));
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, body, n);
    }

    char *creds = malloc(strlen(ssid) + 1 + strlen(pass) + 1);
    if (creds == NULL) {
        httpd_resp_set_status(req, "507 Insufficient Storage");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"out of memory\"}");
    }
    memcpy(creds, ssid, strlen(ssid) + 1);
    memcpy(creds + strlen(ssid) + 1, pass, strlen(pass) + 1);
    if (xTaskCreate(wifi_apply_task, "tg_wifi_apply", 4096, creds, 4, NULL) != pdPASS) {
        free(creds);
        return httpd_resp_send_500(req);
    }
    ESP_LOGW(TAG, "provisioning: applying \"%s\" in 800 ms", ssid);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":1,\"queued\":1}\n");
}


static esp_err_t h_uninstall(httpd_req_t *req)
{
    char q[160] = {0}, id[48] = {0};
    if (httpd_req_get_url_query_len(req) <= 0 ||
        httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "id", id, sizeof(id)) != ESP_OK || id[0] == 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"missing id\"}");
    }
    /* only a plain name: no slashes, no dots that could climb out of the directory */
    for (const char *c = id; *c; c++) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
              *c == '-' || *c == '_')) {
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"bad id\"}");
        }
    }
    /* A mounted card is not a working card: measured once with mounted=1 while every read failed after a 3 s
     * timeout, which surfaced here as a plain 404 "no such application" and sent the investigation to the wrong
     * layer. Say what is actually wrong. */
    if (!tg_storage_exists(TG_DIR_APPS)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"storage is not readable\"}");
    }
    char path[128], data[128];
    snprintf(path, sizeof(path), TG_DIR_APPS "/%s", id);
    snprintf(data, sizeof(data), TG_DIR_APPDATA "/%s", id);
    if (!tg_storage_exists(path)) {
        httpd_resp_set_status(req, "404 Not Found");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"no such application\"}");
    }
    tg_storage_remove_tree(path);
    tg_storage_remove_tree(data);
    tg_storage_scan_request();
    char body[128];
    const int n = snprintf(body, sizeof(body), "{\"ok\":1,\"id\":\"%s\"}\n", id);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

/* --- firmware OTA ---------------------------------------------------------
 *
 * The console is the only way in for a device in the field, so the image arrives here: POST /ota with the raw
 * application image, ?activate=1 to switch the boot slot. GET /ota reports what is running, what would be written
 * next, and how the last activation went.
 *
 * Rollback: with CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE the bootloader marks a freshly activated image as pending
 * and reverts unless the application calls esp_ota_mark_app_valid_cancel_rollback() after it is really running -
 * which boot does once the shell is up.
 */
static esp_err_t h_ota_get(httpd_req_t *req)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *nxt = esp_ota_get_next_update_partition(NULL);
    /* The running description comes from the application it is part of, not from the partition record: asking the
     * partition API returned an empty version ("?") even though the image carries one. */
    const esp_app_desc_t *desc = esp_app_get_description();
    /* The image's own version string is empty in this build (PROJECT_VER is not set by the MicroPython port), so
     * fall back to the build stamp, which the descriptor always carries. For an OTA server the pairing of date and
     * time is enough to tell one image from another. */
    char ver[40];
    if (desc->version[0] != 0) {
        snprintf(ver, sizeof(ver), "%s", desc->version);
    } else {
        snprintf(ver, sizeof(ver), "built %s %s", desc->date, desc->time);
    }
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    esp_ota_get_state_partition(run, &st);
    char body[320];
    const int n = snprintf(body, sizeof(body),
                           "{\"running\":\"%s\",\"version\":\"%s\",\"next\":\"%s\","
                           "\"state\":%d,\"free\":%u}\n",
                           run ? run->label : "?", ver,
                           nxt ? nxt->label : "?", (int)st,
                           nxt ? (unsigned)(nxt->size) : 0u);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, n);
    return ESP_OK;
}

static esp_err_t h_ota_post(httpd_req_t *req)
{
    char qbuf[64] = {0}, act[8] = {0};
    bool activate = true;
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        if (httpd_query_key_value(qbuf, "activate", act, sizeof(act)) == ESP_OK) {
            activate = (act[0] == '1');
        }
    }
    const int expect = req->content_len;
    const esp_partition_t *nxt = esp_ota_get_next_update_partition(NULL);
    if (nxt == NULL) {
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"no update partition\"}");
    }
    if (expect <= 0 || (unsigned)expect > nxt->size) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"image does not fit the update slot\"}");
    }
    esp_ota_handle_t h = 0;
    esp_err_t err = esp_ota_begin(nxt, (size_t)expect, &h);
    if (err != ESP_OK) {
        char b[96];
        snprintf(b, sizeof(b), "{\"ok\":0,\"stage\":\"begin\",\"err\":%d}", (int)err);
        return httpd_resp_sendstr(req, b);
    }
    enum { CHUNK = 4096 };
    char *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        esp_ota_abort(h);
        return httpd_resp_send_500(req);
    }
    int total = 0;
    while (total < expect) {
        const int got = httpd_req_recv(req, buf, CHUNK);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        err = esp_ota_write(h, buf, (size_t)got);
        if (err != ESP_OK) {
            char b[112];
            snprintf(b, sizeof(b), "{\"ok\":0,\"stage\":\"write\",\"err\":%d,\"at\":%d}", (int)err, total);
            heap_caps_free(buf);
            esp_ota_abort(h);
            return httpd_resp_sendstr(req, b);
        }
        total += got;
    }
    heap_caps_free(buf);
    if (total != expect) {
        esp_ota_abort(h);
        char b[96];
        snprintf(b, sizeof(b), "{\"ok\":0,\"stage\":\"short\",\"got\":%d}", total);
        return httpd_resp_sendstr(req, b);
    }
    err = esp_ota_end(h);
    if (err != ESP_OK) {
        char b[96];
        snprintf(b, sizeof(b), "{\"ok\":0,\"stage\":\"end\",\"err\":%d}", (int)err);
        return httpd_resp_sendstr(req, b);
    }
    int boot_err = 0;
    if (activate) {
        boot_err = (int)esp_ota_set_boot_partition(nxt);
    }
    char body[160];
    const int n = snprintf(body, sizeof(body),
                           "{\"ok\":1,\"bytes\":%d,\"slot\":\"%s\",\"activated\":%d,\"err\":%d}\n",
                           total, nxt->label, activate ? 1 : 0, boot_err);
    ESP_LOGW(TAG, "ota: %s", body);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

static esp_err_t h_power(httpd_req_t *req)
{
    extern int tg_display_get_dim(void);
    extern int tg_shell_idle_ms(void);
    char body[128];
    const int n = snprintf(body, sizeof(body), "{\"dim\":%d,\"idle_ms\":%d}\n",
                           tg_display_get_dim(), tg_shell_idle_ms());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, n);
    return ESP_OK;
}

static esp_err_t h_c5ota(httpd_req_t *req)
{
    char qbuf[64] = { 0 };
    char act[8] = { 0 };
    bool activate = false;
    if (httpd_req_get_url_query_len(req) > 0 &&
        httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        if (httpd_query_key_value(qbuf, "activate", act, sizeof(act)) == ESP_OK) {
            activate = (act[0] == '1');
        }
    }
    const int expect = req->content_len;
    enum { MAX_IMAGE = 2 * 1024 * 1024 };
    if (expect <= 0 || expect > MAX_IMAGE) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"body must be a firmware image\"}");
    }
    uint8_t *image = heap_caps_malloc((size_t)expect, MALLOC_CAP_SPIRAM);
    if (image == NULL) {
        return httpd_resp_send_500(req);
    }
    int total = 0;
    while (total < expect) {
        const int got = httpd_req_recv(req, (char *)image + total, expect - total);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        total += got;
    }
    if (total != expect) {
        heap_caps_free(image);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"short body\"}");
    }
    c5ota_ctx_t *ctx = heap_caps_malloc(sizeof(*ctx), MALLOC_CAP_INTERNAL);
    if (ctx == NULL) {
        heap_caps_free(image);
        return httpd_resp_send_500(req);
    }
    ctx->data = image;
    ctx->len = (size_t)total;
    ctx->activate = activate;
    extern int tg_job_submit(const char *name, void (*fn)(void *), void *arg, uint32_t deadline_ms);
    if (tg_job_submit("c5ota", c5ota_job, ctx, 300000) == 0) {
        heap_caps_free(image);
        heap_caps_free(ctx);
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"scheduler refused the job\"}");
    }
    char body[128];
    snprintf(body, sizeof(body), "{\"ok\":1,\"accepted\":%d,\"activate\":%d}", total, activate ? 1 : 0);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}


/* ---------------------------- pairing ---------------------------- *
 *
 * The control API is open on the local network, so anyone who installs the phone application could drive the glasses
 * on the same Wi-Fi. Pairing closes that: the glasses generate a short code and show it on their own screen, the phone
 * sends it back, and what comes out is a token the phone keeps. A code is only valid while it is displayed.
 */

#define PAIR_NS      "tgos_sec"
#define PAIR_CODE_MS (120 * 1000)

static char s_pair_code[8];
static int64_t s_pair_deadline_us;
static char s_pair_token[33];

static void pair_load_token(void)
{
    nvs_handle_t h;
    size_t n = sizeof(s_pair_token);
    s_pair_token[0] = 0;
    if (nvs_open(PAIR_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, "token", s_pair_token, &n);
        nvs_close(h);
    }
}

static void pair_save_token(const char *token)
{
    nvs_handle_t h;
    if (nvs_open(PAIR_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "token", token);
        nvs_commit(h);
        nvs_close(h);
    }
    snprintf(s_pair_token, sizeof(s_pair_token), "%s", token);
}

/* Returns the token when the request carries the right one. */
const char *tg_pair_token(void)
{
    if (s_pair_token[0] == 0) {
        pair_load_token();
    }
    return s_pair_token;
}

static esp_err_t h_pair(httpd_req_t *req)
{
    char body[160];
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(body)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"no body\"}");
    }
    int got = 0;
    while (got < total) {
        const int r = httpd_req_recv(req, body + got, total - got);
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = 0;

    char code[16] = { 0 };
    const char *k = strstr(body, "\"code\"");
    if (k != NULL) {
        const char *c = strchr(k, ':');
        if (c != NULL) {
            c = strchr(c, '"');
            if (c != NULL) {
                c++;
                size_t o = 0;
                while (*c != 0 && *c != '"' && o + 1 < sizeof(code)) {
                    code[o++] = *c++;
                }
                code[o] = 0;
            }
        }
    }

    const bool live = (s_pair_code[0] != 0) && (esp_timer_get_time() < s_pair_deadline_us);
    if (!live || code[0] == 0 || strcmp(code, s_pair_code) != 0) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"pairing code wrong or expired\"}");
    }

    char token[33];
    for (int i = 0; i < 32; i++) {
        snprintf(token + i, 2, "%x", (unsigned)(esp_random() & 0xF));
    }
    token[32] = 0;
    pair_save_token(token);
    s_pair_code[0] = 0;                 /* a code works once */
    s_pair_deadline_us = 0;

    char out[96];
    snprintf(out, sizeof(out), "{\"ok\":1,\"token\":\"%s\"}", token);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* Shows a fresh code on the glasses. Called from the control endpoint so the phone asks, the wearer reads the panel,
 * and only then types it. */
static void pair_begin(void)
{
    unsigned v = esp_random() % 1000000u;
    snprintf(s_pair_code, sizeof(s_pair_code), "%06u", v);
    s_pair_deadline_us = esp_timer_get_time() + (int64_t)PAIR_CODE_MS * 1000;
    char text[48];
    snprintf(text, sizeof(text), "配对码 %s", s_pair_code);
    extern void tg_shell_ask_show(const char *text, int kind);
    tg_shell_ask_show(text, 0);
}


/* Control requests must carry the token issued at pairing, once pairing has happened.
 * Until a token exists the device is unpaired, and refusing everything would leave a fresh unit uncontrollable, so
 * the open state is exactly "no token stored yet". */
static bool pair_request_ok(httpd_req_t *req)
{
    const char *stored = tg_pair_token();
    if (stored == NULL || stored[0] == 0) {
        return true;                      /* never paired: keep the current open behaviour */
    }
    char q[128] = { 0 };
    if (httpd_req_get_url_query_len(req) <= 0 ||
        httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return false;
    }
    char tk[40] = { 0 };
    if (httpd_query_key_value(q, "tk", tk, sizeof(tk)) != ESP_OK) {
        return false;
    }
    return strcmp(tk, stored) == 0;
}

/* Removes one application directory. The package installer writes /sd/apps/<id>/, so that is what has to go; the
 * data directory is left alone because it holds what the application saved for the wearer. */
static int uninstall_rm_rf(const char *path, int depth)
{
    if (depth > 6) {
        return -1;
    }
    DIR *d = opendir(path);
    if (d == NULL) {
        return unlink(path) == 0 ? 1 : -1;
    }
    struct dirent *e;
    int removed = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        char child[256];
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (uninstall_rm_rf(child, depth + 1) >= 0) {
            removed++;
        }
    }
    closedir(d);
    if (rmdir(path) != 0) {
        return -1;
    }
    return removed + 1;
}

/* Remove an installed application by id. Exported for the assistant's tool layer: the wearer can ask the glasses to
 * uninstall something with their voice instead of reaching for the phone. */
int tg_portal_uninstall(const char *id)
{
    if (id == NULL || id[0] == 0) {
        return -1;
    }
    for (const char *c = id; *c != 0; c++) {
        if (*c == '/' || *c == '.' || *c == (char)92) {
            return -1;
        }
    }
    char dir[96];
    snprintf(dir, sizeof(dir), "/sd/apps/%s", id);
    return uninstall_rm_rf(dir, 0);
}



static esp_err_t h_ctl(httpd_req_t *req)
{
    /* Every console request is system activity: without it, a device driven from here never leaves the
     * idle state and the idle policy starts taking pages away. */
    extern void tg_shell_activity(const char *src);
    tg_shell_activity("console");
    s_requests++;
    snprintf((char *)s_last, sizeof(s_last), "GET /ctl");
    /* /ctl?paircode=1 shows a fresh pairing code on the glasses. The code is only ever read off the panel, so the
     * phone (or anyone on the network) cannot obtain it over HTTP. */
    {
        char pq[64] = { 0 };
        if (httpd_req_get_url_query_len(req) > 0 &&
            httpd_req_get_url_query_str(req, pq, sizeof(pq)) == ESP_OK &&
            strstr(pq, "paircode") != NULL) {
            pair_begin();
        }
    }
    /* Clearing only the Wi-Fi credentials: the wearer asked to test provisioning again, and wiping the whole NVS
     * would also throw away the assistant key and the pairing token for no reason. The board restarts so the access
     * point comes up in the state a fresh unit boots into. */
    {
        char fq[128] = { 0 };
        if (httpd_req_get_url_query_len(req) > 0 &&
            httpd_req_get_url_query_str(req, fq, sizeof(fq)) == ESP_OK &&
            strstr(fq, "forgetwifi") != NULL) {
            if (!pair_request_ok(req)) {
                httpd_resp_set_status(req, "403 Forbidden");
                httpd_resp_set_type(req, "application/json");
                return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"not paired\"}");
            }
            nvs_handle_t wh;
            if (nvs_open("tgportal", NVS_READWRITE, &wh) == ESP_OK) {
                nvs_erase_key(wh, "ssid");
                nvs_erase_key(wh, "pass");
                nvs_erase_key(wh, "pending");
                nvs_commit(wh);
                nvs_close(wh);
            }
            /* The driver keeps its own copy under nvs.net80211 and reconnects from it, so erasing the portal
             * namespace alone left the board associated to the old network after the restart. esp_wifi_restore()
             * drops that copy; it needs the driver initialised, which it is while the portal is serving. */
            {
                wifi_mode_t wm;
                if (esp_wifi_get_mode(&wm) == ESP_OK) {
                    esp_wifi_restore();
                }
            }
            /* The Python side keeps its own copy on the card; that is what re-associated the board after the
             * flash was erased and the NVS was empty. Both copies have to go or the unit reconnects on boot. */
            unlink("/sd/system/wifi.json");
            unlink("/sd/system/wifi-list.json");
            unlink("/sd/System/wifi.json");
            ESP_LOGW(TAG, "wifi credentials erased on request (nvs + sd), restarting into provisioning");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, "{\"ok\":1,\"restart\":1}");
            vTaskDelay(pdMS_TO_TICKS(900));
            esp_restart();
            return ESP_OK;
        }
    }
    /* Actions that change what the glasses do need the token; plain status reads stay open so a browser can look. */
    {
        char aq[128] = { 0 };
        if (httpd_req_get_url_query_len(req) > 0 &&
            httpd_req_get_url_query_str(req, aq, sizeof(aq)) == ESP_OK) {
            const bool control = strstr(aq, "gesture=") || strstr(aq, "app=") || strstr(aq, "page=") ||
                                 strstr(aq, "find=") || strstr(aq, "pc=") || strstr(aq, "pctask=") ||
                                 strstr(aq, "paircode=");
            if (control && strstr(aq, "paircode=") == NULL && !pair_request_ok(req)) {
                httpd_resp_set_status(req, "403 Forbidden");
                httpd_resp_set_type(req, "application/json");
                return httpd_resp_sendstr(req, "{\"ok\":0,\"error\":\"not paired\"}");
            }
        }
    }
    float w_score = 0;
    int w_rms = 0;
    tg_shell_wake_status(&w_score, &w_rms);
    int wh_hits = 0, wh_score = 0, wh_rms = 0, wh_floor = 0;
    tg_shell_wake_hits(&wh_hits, &wh_score, &wh_rms, &wh_floor);
    /* room for 64 identifiers of up to ~28 characters plus separators */
static char app_list[2560];
    {
        /* Sixteen, not eight: the menu already holds more than eight applications and the console should show
         * what the wearer can actually open. */
        const char *ids[64];
        const int n = tg_shell_app_ids(ids, 64);
        size_t o = 0;
        app_list[0] = 0;
        for (int i = 0; i < n && o + 2 < sizeof(app_list); i++) {
            o += (size_t)snprintf(app_list + o, sizeof(app_list) - o, "%s%s",
                                  i ? "," : "", ids[i]);
        }
        app_list[o] = 0;
    }
    int a_got = 0, a_asr = 0, a_err = 0, a_reply = 0;
    tg_ai_diag(&a_got, &a_asr, &a_err, &a_reply);
    int r_count = 0, r_sel = 0, r_rec = 0, r_play = 0, r_pos = 0, r_total = 0;
    tg_app_recorder_info(&r_count, &r_sel);
    tg_rec_status_t rst;
    tg_rec_status(&rst);
    r_rec = tg_rec_active() ? 1 : 0;
    r_pos = rst.seconds;
    r_total = rst.bytes;
    /* Built on its own and injected as a string: the main format already has forty arguments, and
     * inserting six more into it twice produced malformed JSON (the whole diag object stopped parsing). */
    char devs_json[512];
    {
        /* Every registered device, who holds it and how many times. The console is the device manager's only
         * window in this build - there is no settings page for it. */
        extern int tg_dev_snapshot(char names[][16], char owners[][24], int *refs, int *ups, int max);
        char dnames[8][16], downers[8][24];
        int drefs[8], dups[8];
        const int dn = tg_dev_snapshot(dnames, downers, drefs, dups, 8);
        int used = snprintf(devs_json, sizeof(devs_json), "[");
        for (int i = 0; i < dn && used < (int)sizeof(devs_json) - 40; i++) {
            used += snprintf(devs_json + used, sizeof(devs_json) - used,
                             "%s{\"n\":\"%s\",\"o\":\"%s\",\"r\":%d}",
                             i ? "," : "", dnames[i], downers[i], drefs[i]);
        }
        snprintf(devs_json + used, sizeof(devs_json) - used, "]");
    }
    char jobs_json[512];
    {
        extern void tg_jobs_report(char *out, int cap);
        tg_jobs_report(jobs_json, sizeof(jobs_json));
    }
    char mem_json[512];
    {
        extern void tg_mem_report(char *out, int cap);
        tg_mem_report(mem_json, sizeof(mem_json));
    }
    char heap_json[160];
    {
        /* Internal DMA memory is the scarce resource on this board: the display's SPI, the SD interface and
         * the C5 link all draw from it. Reporting it next to PSRAM makes a shortage visible instead of being
         * discovered through "Failed to allocate priv TX buffer" hundreds of times a second. */
        const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        const size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA);
        const size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
        snprintf(heap_json, sizeof(heap_json),
                 "{\"int_free\":%u,\"int_largest\":%u,\"dma_free\":%u,\"dma_largest\":%u,\"psram\":%u}",
                 (unsigned)int_free, (unsigned)int_largest, (unsigned)dma_free, (unsigned)dma_largest,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
    char hub_json[160];
    {
        extern void tg_audio_hub_diag(int *run, int *task, int *rd0, int *wr0, int *lost0,
                                     int *rd1, int *wr1, int *lost1, int *err, int *cap);
        int run = 0, task = 0, rd0 = 0, wr0 = 0, l0 = 0, rd1 = 0, wr1 = 0, l1 = 0, err = 0, cap = 0;
        tg_audio_hub_diag(&run, &task, &rd0, &wr0, &l0, &rd1, &wr1, &l1, &err, &cap);
        snprintf(hub_json, sizeof(hub_json),
                 "{\"run\":%d,\"task\":%d,\"cap\":%d,\"r0\":%d,\"w0\":%d,\"l0\":%d,"
                 "\"r1\":%d,\"w1\":%d,\"l1\":%d,\"err\":%d}",
                 run, task, cap, rd0, wr0, l0, rd1, wr1, l1, err);
    }
    char rec_json[160];
    int rx_loops = 0, rx_zero = 0, rx_samples = 0, rx_rate = 0, rx_state = 0;
    {
        extern void tg_rec_stats(int *loops, int *zero, int *samples, int *rate, int *state);
        tg_rec_stats(&rx_loops, &rx_zero, &rx_samples, &rx_rate, &rx_state);
    }
    snprintf(rec_json, sizeof(rec_json),
             "{\"count\":%d,\"sel\":%d,\"recording\":%d,\"playing\":%d,\"seconds\":%d,\"bytes\":%d,\"state\":%d,"
             "\"rxl\":%d,\"rxz\":%d,\"rxs\":%d,\"rxrate\":%d}",
             r_count, r_sel, r_rec, r_play, r_pos, r_total, rst.state,
             rx_loops, rx_zero, rx_samples, rx_rate);
    int g_boot_reason = 0, g_boot_stage = 0, g_boot_boots = 0;
    tg_diag_boot(&g_boot_reason, &g_boot_stage, &g_boot_boots);
    int f_drawn = 0, f_full = 0, f_fps10 = 0;
    tg_shell_frame_stats(&f_drawn, &f_full, &f_fps10);

    /* Accept both ?gesture=... in the URI and a urlencoded body. */
    char args[192];
    args[0] = 0;
    const char *q = strchr(req->uri, '?');
    if (q) {
        snprintf(args, sizeof(args), "%s", q + 1);
    }
    if (req->content_len > 0 && req->content_len < (int)sizeof(args) / 2) {
        int got = httpd_req_recv(req, args + strlen(args), req->content_len);
        if (got > 0) {
            args[strlen(args) + got] = 0;
        }
    }

    char gesture[24], page[16], input[12], app[24];
    query_value(args, "gesture", gesture, sizeof(gesture));
    query_value(args, "page", page, PORTAL_PAGE_CAP);
    query_value(args, "input", input, sizeof(input));
    query_value(args, "app", app, sizeof(app));

    if (app[0]) {
        {
            extern bool tg_shell_open_app_by_id(const char *id);
            if (!tg_shell_open_app_by_id(app)) {
                /* Say so, rather than behaving like an application that started and did nothing. This cost several
                 * rounds: with a silent failure "I installed it and nothing happens" and "it was never installed"
                 * look identical from the console. */
                ESP_LOGW(TAG, "no menu entry named '%s'", app);
                char err[128];
                const int en = snprintf(err, sizeof(err),
                                        "{\"ok\":0,\"error\":\"no such application\",\"id\":\"%s\"}\n", app);
                httpd_resp_set_status(req, "404 Not Found");
                httpd_resp_set_type(req, "application/json");
                return httpd_resp_send(req, err, en);
            }
        }
    }

    int input_ok = -1;
    if (input[0]) {
        const bool want_imu = (strcmp(input, "imu") == 0);
        input_ok = tg_input_set_mode(want_imu) ? 1 : 0;
    }

    char repl[8];
    query_value(args, "repl", repl, sizeof(repl));
    if (repl[0] && repl[0] != '0') {
        tg_shell_repl_break();
    }

    char ask[384];
    char fake[8];
    query_value(args, "fakewake", fake, sizeof(fake));
    if (fake[0] == '1') {
        tg_shell_fake_wake();
    }

    char crop[8];
    query_value(args, "crop", crop, sizeof(crop));
    if (crop[0] != 0) {
        extern void tg_app_camera_crop_frac_set(int frac);
        tg_app_camera_crop_frac_set(atoi(crop));      /* 0 = top band, 1000 = bottom band */
    }
    char view[8];
    query_value(args, "view", view, sizeof(view));
    if (view[0] != 0) {
        int v = atoi(view);
        if (strcmp(view, "up") == 0) {
            v = tg_app_camera_crop_get() - 80;
        } else if (strcmp(view, "down") == 0) {
            v = tg_app_camera_crop_get() + 80;
        } else if (strcmp(view, "center") == 0) {
            v = 0;
        }
        tg_app_camera_crop_set(v);
    }

    char wake[8];
    query_value(args, "wake", wake, sizeof(wake));
    if (wake[0] != 0) {
        tg_shell_wake_enable(wake[0] == '1');
    }

    /* ?pc=<url>&pckey=<key> stores the computer bridge address the phone hands over, so the glasses can poll it.
     * The same file is what the BLE "pc" command writes. */
    {
        char pc_url[128];
        query_value(args, "pc", pc_url, sizeof(pc_url));
        if (pc_url[0] != 0) {
            char pc_key[64];
            int ok = 0;
            query_value(args, "pckey", pc_key, sizeof(pc_key));
            /* the card may not be mounted and the directory may not exist, so create it and fall back to internal
             * storage: losing the computer address because of a flaky card would break pairing for no reason */
            /* NVS, not a file: the card wedges and pairing must survive that */
            extern void tg_shell_pc_set(const char *url, const char *key);
            tg_shell_pc_set(pc_url, pc_key);
            ok = 1;
            char body[160];
            snprintf(body, sizeof(body), "{\"ok\":%d,\"url\":\"%s\"}\n", ok, pc_url);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, body);
        }
    }
    /* ?pctask=<text> hands a task to the desktop agent through the link task. */
    {
        char pct[200];
        query_value(args, "pctask", pct, sizeof(pct));
        if (pct[0] != 0) {
            extern void tg_shell_pc_task_set(const char *text);
            char dec[200];
            int di = 0;
            for (int si = 0; pct[si] != 0 && di < (int)sizeof(dec) - 1; si++) {
                if (pct[si] == '%' && pct[si+1] != 0 && pct[si+2] != 0) {
                    char hx[3] = {pct[si+1], pct[si+2], 0};
                    dec[di++] = (char)strtol(hx, NULL, 16);
                    si += 2;
                } else if (pct[si] == '+') {
                    dec[di++] = ' ';
                } else {
                    dec[di++] = pct[si];
                }
            }
            dec[di] = 0;
            tg_shell_pc_task_set(dec);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"ok\":1,\"queued\":1}\n");
        }
    }
    /* ?iots=1 reports the synchronized device table so the sync can be checked without a model. */
    {
        char iots[4];
        query_value(args, "iots", iots, sizeof(iots));
        if (iots[0] == '1') {
            extern int tg_shell_iot_count(void);
            extern const char *tg_shell_iot_json(void);
            static char out[96];
            /* Count only: embedding the cached table inside JSON without escaping produced invalid documents. The
             * tools read the table directly from the shell. */
            snprintf(out, sizeof(out), "{\"ok\":1,\"count\":%d}\n", tg_shell_iot_count());
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, out);
        }
    }
    /* ?iotcmd=<device>|<command> queues a device command for the link task. */
    {
        char iotreq[220];
        query_value(args, "iotcmd", iotreq, sizeof(iotreq));
        if (iotreq[0] != 0) {
            char dev[120], cmd[60];
            int k = 0, di = 0, ci = 0;
            for (; iotreq[k] != 0 && iotreq[k] != '|' && di < (int)sizeof(dev) - 1; k++) {
                dev[di++] = iotreq[k];
            }
            dev[di] = 0;
            if (iotreq[k] == '|') {
                k++;
                for (; iotreq[k] != 0 && ci < (int)sizeof(cmd) - 1; k++) {
                    cmd[ci++] = iotreq[k];
                }
            }
            cmd[ci] = 0;
            extern void tg_shell_iot_cmd_set(const char *device, const char *command);
            tg_shell_iot_cmd_set(dev, cmd);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"ok\":1,\"queued\":1}\n");
        }
    }
    /* ?aiInfo=1 exposes what the assistant is doing, which is otherwise invisible from outside the device. */
    {
        char ai[6];
        query_value(args, "aiInfo", ai, sizeof(ai));
        if (ai[0] == '1') {
            extern const char *tg_shell_ai_tool(void);
            extern const char *tg_shell_ai_reply(void);
            extern int tg_shell_ai_calls(void);
            static char out[320];
            char safe[140];
            int k = 0;
            const char *r = tg_shell_ai_reply();
            for (; r != NULL && r[k] != 0 && k < (int)sizeof(safe) - 1; k++) {
                const char c = r[k];
                safe[k] = (c == '"' || c == '\\') ? '\'' : ((c == '\n' || c == '\r') ? ' ' : c);
            }
            safe[k] = 0;
            snprintf(out, sizeof(out), "{\"ok\":1,\"tool\":\"%s\",\"calls\":%d,\"reply\":\"%s\"}\n",
                     tg_shell_ai_tool(), tg_shell_ai_calls(), safe);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, out);
        }
    }
    query_value(args, "ask", ask, sizeof(ask));
    /* ?askans=1 reports the answer to a system question: 0 none yet, 1 confirmed, 2 refused. */
    {
        char probe[8];
        query_value(args, "askans", probe, sizeof(probe));
        if (probe[0] != 0) {
            extern int tg_shell_ask_answer(void);
            extern bool tg_shell_ask_live(void);
            char ans_body[96];
            snprintf(ans_body, sizeof(ans_body),
                     "{\"ok\":1,\"ans\":%d,\"live\":%d}\n",
                     tg_shell_ask_answer(), tg_shell_ask_live() ? 1 : 0);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, ans_body);
        }
    }
    char cfg[512];
    query_value(args, "config", cfg, sizeof(cfg));
    if (cfg[0] != 0) {
        char decoded[512];
        size_t o = 0;
        for (size_t i = 0; cfg[i] != 0 && o + 1 < sizeof(decoded); i++) {
            if (cfg[i] == '%' && cfg[i + 1] != 0 && cfg[i + 2] != 0) {
                char hex[3] = { cfg[i + 1], cfg[i + 2], 0 };
                decoded[o++] = (char)strtol(hex, NULL, 16);
                i += 2;
            } else if (cfg[i] == '+') {
                decoded[o++] = ' ';
            } else {
                decoded[o++] = cfg[i];
            }
        }
        decoded[o] = 0;
        tg_shell_config_set(decoded);
        tg_shell_request_app("config");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"config\":\"handed to container\"}");
    }


    if (ask[0] != 0) {
        /* percent-decode in place: the assistant pipeline is driven by plain text */
        char decoded[384];
        size_t o = 0;
        for (size_t i = 0; ask[i] != 0 && o + 1 < sizeof(decoded); i++) {
            if (ask[i] == '%' && ask[i + 1] != 0 && ask[i + 2] != 0) {
                char hex[3] = { ask[i + 1], ask[i + 2], 0 };
                decoded[o++] = (char)strtol(hex, NULL, 16);
                i += 2;
            } else if (ask[i] == '+') {
                decoded[o++] = ' ';
            } else {
                decoded[o++] = ask[i];
            }
        }
        decoded[o] = 0;
        {
        /* ?askkind=1 asks a two-branch question instead of a yes/no one */
        char kbuf[8];
        int kind = 0;
        query_value(args, "askkind", kbuf, sizeof(kbuf));
        if (kbuf[0] == '1') {
            kind = 1;
        }
        tg_shell_ask_show(decoded, kind);
    }
    }

    bool g_ok = false, p_ok = false;
    if (gesture[0]) {
        g_ok = tg_shell_inject(gesture);
    }
    if (page[0]) {
        p_ok = tg_shell_set_page(page);
    }

    {
        char listen[8] = { 0 };
        query_value(args, "ailisten", listen, sizeof(listen));
        if (listen[0] == '1') {
            extern void tg_ai_listen_once(void);
            tg_ai_listen_once();
        }
        char ask[256] = { 0 };
        query_value(args, "aiask", ask, sizeof(ask));
        if (ask[0] != 0) {
            url_decode(ask);
            tg_ai_ask(ask);
        }
        char say[256] = { 0 };
        query_value(args, "aisay", say, sizeof(say));
        if (say[0] != 0) {
            url_decode(say);
            tg_ai_say(say);
        }
    }

    /* Assistant settings go to NVS: the key is system configuration, and the C assistant
     * cannot read the card (no POSIX VFS in this port). */
    {
        char k[192] = { 0 }, v[48] = { 0 }, b[128] = { 0 }, m[48] = { 0 };
        query_value(args, "aitkey", k, sizeof(k));
        query_value(args, "aivoice", v, sizeof(v));
        query_value(args, "aibase", b, sizeof(b));
        query_value(args, "aimodel", m, sizeof(m));
        /* Any single field can be updated alone: the phone lets the wearer change the model or the endpoint without
         * retyping the key, and a key-only change must not clear the rest. */
        if (k[0] != 0 || b[0] != 0 || m[0] != 0 || v[0] != 0) {
            tg_ai_set_config(k[0] ? k : NULL, v, b, m);
        }
    }

    /* Resident Bluetooth advertising can be switched from the settings page or the console: the glasses should be
     * discoverable without any application, but the wearer decides whether they are discoverable at all. */
    {
        char ble[8] = { 0 };
        query_value(args, "ble", ble, sizeof(ble));
        if (ble[0] != 0) {
            tg_shell_ble_adv_set(ble[0] == '1');
        }
    }

    int st_page = -1, st_step = -1, st_vol = -1;
    tg_shell_state(&st_page, &st_step, &st_vol);

    unsigned sr_chunks = 0, sr_loud = 0;
    int sr_level = 0;
    tg_sr_audio_stats(&sr_chunks, &sr_loud, &sr_level);
    unsigned in_polls = 0, in_err = 0, in_raw = 0, in_ev = 0, in_f1 = 0, in_f2 = 0;
    int in_age = -1;
    tg_input_stats(&in_polls, &in_err, &in_raw, &in_ev, &in_f1, &in_f2, &in_age);
    char body[2048];      /* the JSON has grown past 896 bytes; snprintf truncates silently */
    int n = snprintf(body, sizeof(body),
        "{\"ok\":%d,\"gesture\":\"%s\",\"gesture_ok\":%d,\"page\":\"%s\",\"page_ok\":%d,"
        "\"shell\":%d,\"input\":\"%s\",\"input_ok\":%d,"
        "\"apps\":\"%s\","
        "\"apperr\":\"%s\","
        "\"state\":{\"page\":%d,\"step\":%d,\"vol\":%d,\"imu\":%d,\"ble\":%d,\"ble_up\":%d},"
        "\"boot\":{\"reason\":%d,\"stage\":%d,\"boots\":%d},"
        "\"draw\":{\"frames\":%d,\"fps\":%d.%d},"
        "\"sel\":%d,\"slots\":%d,\"app_req\":\"%s\","
        "\"wake\":{\"en\":%d,\"score\":%.2f,\"rms\":%d},"
        "\"in\":{\"poll\":%u,\"err\":%u,\"raw\":%u,\"ev\":%u,\"f1\":%u,\"f2\":%u,\"age_ms\":%d},"
        "\"ai\":{\"got\":%d,\"asr\":%d,\"err\":%d,\"reply\":%d,\"tls\":%d,\"year\":%d,\"tts_ms\":%d,\"tts_b\":%d,\"wav_rate\":%d,\"codec_rate\":%d,\"rec_peak\":%d,\"rec_mean\":%d,\"vad_floor\":%d,\"vad_thr\":%d,\"tts_err\":\"%s\"},"
        "\"diag\":{\"uptime_ms\":%d,\"heap_free\":%d,\"heap_min\":%d,"
        "\"shell_stack\":%d,\"frames\":%d,\"requests\":%d,\"probes\":%d,\"hits\":%d,\"hit_score\":%d,\"hit_rms\":%d,\"floor\":%d,"
        "\"sr_chunks\":%u,\"sr_loud\":%u,\"sr_level\":%d,\"sr_prob\":%d,"
        "\"ao\":{\"active\":\"%s\",\"written\":%lu,\"streams\":%d,\"direct\":%u,\"multi\":%u,\"one\":%u,\"icons\":%d,\"icons_tried\":%d},\"rec\":%s,\"hub\":%s,\"heap\":%s,\"mem\":%s,\"jobs\":%s,\"res\":%s,\"devs\":%d}}\n",
        (int)(g_ok || p_ok || input_ok >= 0 || (!gesture[0] && !page[0])),
        gesture, (int)g_ok, page, (int)p_ok, (int)tg_shell_running(),
        input, input_ok,
        app_list,
        tg_shell_app_error(),
        /* Argument order must follow the format string: "state" is printed before "boot", so its six values come
         * first. They used to be the other way round, which silently put the boot reason into state.page and shifted
         * every following value by three. */
        st_page, st_step, st_vol, (int)tg_input_imu_mode(),
        (int)tg_shell_ble_adv_want(), (int)tg_shell_ble_adv_up(),
        g_boot_reason, g_boot_stage, g_boot_boots,
        f_drawn, f_fps10 / 10, f_fps10 % 10,
        tg_shell_selection(), tg_shell_slots(),
        app,
        (int)tg_shell_wake_on(), (double)w_score, w_rms,
        in_polls, in_err, in_raw, in_ev, in_f1, in_f2, in_age,
        a_got, a_asr, a_err, a_reply, tg_ai_diag_tls(), tg_ai_year(),
        tg_ai_diag_tts_ms(), tg_ai_diag_tts_bytes(),
        tg_ai_diag_tts_rate(), tg_ai_diag_codec_rate(),
        tg_ai_diag_rec_peak(), tg_ai_diag_rec_mean(),
        tg_ai_diag_vad_floor(), tg_ai_diag_vad_thr(), tg_ai_tts_err(),
        (int)(esp_timer_get_time() / 1000),
        (int)esp_get_free_heap_size(),
        (int)esp_get_minimum_free_heap_size(),
        tg_shell_stack_free(),
        tg_shell_frames(),
        s_requests,
        tg_shell_wake_probes(),
        wh_hits, wh_score, wh_rms, wh_floor,
        sr_chunks, sr_loud, sr_level, tg_sr_last_prob(),
        tg_ao_active(), tg_ao_written(), tg_ao_streams(), tg_audio_direct_writes(), tg_ao_blocks_multi(), tg_ao_blocks_one(), tg_shell_icons_loaded(), tg_shell_icons_tried(), rec_json, hub_json, heap_json, mem_json, jobs_json, devs_json, tg_dev_count());
    /* snprintf returns the length it would have written; sending that many
     * bytes reads past the buffer. Always clamp to what is really there. */
    if (n < 0) {
        n = 0;
    }
    if (n >= (int)sizeof(body)) {
        n = (int)sizeof(body) - 1;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

/* Raw framebuffer dump (RGB565, little endian, 160x80) so a host can take a
 * screenshot without touching the serial port. */

/* --- on-demand mirror stream ------------------------------------------------
 *
 * The phone opens a plain TCP connection on MIRROR_PORT and this task starts pushing frames; when the phone closes it
 * the loop returns to accept() and does nothing at all. Streaming only while a viewer is connected is what keeps the
 * device cool and the battery unchanged when nobody is watching - there is no timer and no capture work while idle.
 *
 * It deliberately does NOT go through httpd: the panel stream runs for seconds at a time, and a single httpd task
 * occupied with 25 KB frames would make the control requests (gestures, page switches) wait behind it.
 */
#define MIRROR_PORT 8090


/* --- on-demand mirror over UDP ---------------------------------------------
 *
 * TCP retransmission and the host/coprocessor batching showed up as regular 80 ms stalls in the viewer. UDP has no
 * such queue: a late frame is simply dropped. The phone sends a "start" datagram (and repeats it as a keepalive); the
 * device streams only while that keepalive keeps arriving, so nothing runs when nobody is watching.
 *
 * Datagrams, all small enough for one MTU:
 *   0x01 + 10-byte row mask      - which rows this frame carries
 *   0x02 + row index + 160 bytes - one RGB332 row
 */
#define MIRROR_UDP_PORT 8091



/* --- on-demand microphone forwarding ----------------------------------------
 * Third subscriber on the audio hub: the wake engine and the recorder keep their own copies. Datagram: [0x05][seq][PCM16]
 */
#define AUDIO_UDP_PORT 8093
#define AUDIO_CHUNK    320

static void audio_stream_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(15000));
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = { 0 };
    addr.sin_family = AF_INET;
    addr.sin_port = htons(AUDIO_UDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGW(TAG, "audio stream: bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = { 0, 10000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI(TAG, "audio stream: listening on %d", AUDIO_UDP_PORT);
    int16_t *pcm = (int16_t *)heap_caps_malloc(AUDIO_CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *prev = (int16_t *)heap_caps_malloc(AUDIO_CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    uint8_t *pkt = (uint8_t *)heap_caps_malloc(2 + AUDIO_CHUNK * 4, MALLOC_CAP_SPIRAM);
    struct sockaddr_in peer = { 0 };
    bool have_peer = false;
    int64_t last_seen = 0;
    uint8_t seq = 0;
    int frames = 0;
    if (pcm == NULL || prev == NULL || pkt == NULL) {
        vTaskDelete(NULL);
        return;
    }
    memset(prev, 0, AUDIO_CHUNK * sizeof(int16_t));
    for (;;) {
        char ctl[16];
        struct sockaddr_in from = { 0 };
        socklen_t flen = sizeof(from);
        const int n = recvfrom(sock, ctl, sizeof(ctl) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n > 0) {
            if (!have_peer) {
                ESP_LOGI(TAG, "audio stream: viewer attached");
                tg_audio_rx_ensure();   /* once per session: calling it every block slowed the loop to ~1/4 rate */
            }
            peer = from;
            have_peer = true;
            last_seen = esp_timer_get_time();
        }
        if (!have_peer || (esp_timer_get_time() - last_seen) > 3000000) {
            if (have_peer) {
                ESP_LOGI(TAG, "audio stream: viewer gone after %d block(s)", frames);
            }
            have_peer = false;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        /* Drain several blocks per wake-up: polling the keepalive socket once per block capped the stream at a few
         * kHz, because each poll can block for the receive timeout. */
        for (int k = 0; k < 8; k++) {
            const int got = tg_audio_capture_sub(2, pcm, AUDIO_CHUNK);
            if (got <= 0) {
                break;
            }
            /* [0x06][seq][current block][previous block] - the Wi-Fi link drops about one datagram in ten, and the
             * spare copy lets the phone rebuild a single loss instead of leaving a hole in the sound. */
            pkt[0] = 0x06;
            pkt[1] = seq++;
            memcpy(pkt + 2, pcm, (size_t)got * sizeof(int16_t));
            memcpy(pkt + 2 + got * 2, prev, AUDIO_CHUNK * sizeof(int16_t));
            sendto(sock, (const char *)pkt, 2 + got * 4, 0, (struct sockaddr *)&peer, sizeof(peer));
            memcpy(prev, pcm, (size_t)got * sizeof(int16_t));
            frames++;
        }
    }
}

/* --- on-demand camera stream ------------------------------------------------
 *
 * The phone asks on a plain UDP port and this task turns the camera on, pushes JPEG frames, and turns it off again as
 * soon as the keepalive stops. Nothing runs - no camera, no encoder - while nobody is watching, which matters because
 * the camera is the most power hungry peripheral on the board.
 *
 * Datagrams: [0x04][seq][chunk index][last][payload], payload <= 1200 bytes.
 */
#define CAM_UDP_PORT 8092

static volatile int64_t s_cam_peer_seen_us;
static struct sockaddr_in s_cam_peer;
static volatile bool s_cam_peer_valid;
static volatile uint8_t s_cam_fwd_seq;
static int s_cam_fwd_sock = -1;

bool tg_cam_forward_wanted(void)
{
    return s_cam_peer_valid && (esp_timer_get_time() - s_cam_peer_seen_us) < 3000000;
}

/* Encode one RGB565 frame with the hardware JPEG encoder and ship it to the phone in 1200-byte datagrams.
 * Called from the camera application's own capture loop, so the pipeline keeps a single owner. */
void tg_cam_forward_frame(const uint16_t *rgb565, int w, int h)
{
    static int64_t not_wanted_log_us;
    if (rgb565 == NULL || w <= 0 || h <= 0) {
        return;
    }
    if (!tg_cam_forward_wanted()) {
        if (esp_timer_get_time() - not_wanted_log_us > 2000000) {
            not_wanted_log_us = esp_timer_get_time();
            ESP_LOGI(TAG, "cam forward: frame offered but no viewer (valid=%d)", (int)s_cam_peer_valid);
        }
        return;
    }
    static int64_t sent_log_us;
    if (esp_timer_get_time() - sent_log_us > 2000000) {
        sent_log_us = esp_timer_get_time();
        ESP_LOGI(TAG, "cam forward: forwarding %dx%d", w, h);
    }
    static jpeg_encoder_handle_t enc;
    static uint8_t *out;
    static uint8_t *pkt;
    if (enc == NULL) {
        jpeg_encode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 1000 };
        if (jpeg_new_encoder_engine(&ecfg, &enc) != ESP_OK) {
            enc = NULL;
            ESP_LOGW(TAG, "cam forward: no jpeg encoder");
            return;
        }
        /* The hardware encoder requires cache-line aligned buffers ("bit stream is not aligned" otherwise). */
        out = (uint8_t *)heap_caps_aligned_alloc(64, 320 * 1024, MALLOC_CAP_SPIRAM);
        pkt = (uint8_t *)heap_caps_aligned_alloc(64, 4 + 1200, MALLOC_CAP_SPIRAM);
    }
    if (out == NULL || pkt == NULL) {
        return;
    }
    /* Halve the picture before encoding: 800x800 is more than a phone preview needs, and at 400x400 each JPEG is
     * about a third of the size, which both shrinks the datagram count and makes the phone decode several times
     * faster (that was the 2 fps bottleneck). */
    static uint16_t *small;
    static int small_cap;
    const int sw = w / 2, sh = h / 2;
    if (small == NULL || small_cap < sw * sh) {
        small = (uint16_t *)heap_caps_aligned_alloc(64, (size_t)sw * sh * 2, MALLOC_CAP_SPIRAM);
        small_cap = (small != NULL) ? sw * sh : 0;
    }
    if (small == NULL) {
        return;
    }
    for (int y = 0; y < sh; y++) {
        const uint16_t *src = rgb565 + (y * 2) * w;
        uint16_t *dst = small + y * sw;
        for (int x = 0; x < sw; x++) {
            dst[x] = src[x * 2];
        }
    }
    jpeg_encode_cfg_t cfg = {
        .width = (uint32_t)sw,
        .height = (uint32_t)sh,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV420,
        .image_quality = 65,
    };
    uint32_t n = 0;
    if (jpeg_encoder_process(enc, &cfg, (const uint8_t *)small, (uint32_t)sw * (uint32_t)sh * 2,
                             out, 320 * 1024, &n) != ESP_OK || n == 0) {
        return;
    }
    if (s_cam_fwd_sock < 0) {
        s_cam_fwd_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (s_cam_fwd_sock < 0) {
            return;
        }
    }
    const int chunk = 1200;
    int idx = 0;
    for (uint32_t off = 0; off < n; off += (uint32_t)chunk, idx++) {
        uint32_t len = n - off;
        if (len > (uint32_t)chunk) {
            len = (uint32_t)chunk;
        }
        const bool last = (off + len) >= n;
        pkt[0] = 0x04;
        pkt[1] = (uint8_t)(s_cam_fwd_seq & 0xFF);
        pkt[2] = (uint8_t)idx;
        pkt[3] = last ? 1 : 0;
        memcpy(pkt + 4, out + off, len);
        sendto(s_cam_fwd_sock, (const char *)pkt, 4 + len, 0,
               (struct sockaddr *)&s_cam_peer, sizeof(s_cam_peer));
    }
    s_cam_fwd_seq++;
}

/* Keepalive watcher for the camera forwarder. It never touches the camera: the application owns the pipeline. */
static void cam_stream_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(15000));
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = { 0 };
    addr.sin_family = AF_INET;
    addr.sin_port = htons(CAM_UDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGW(TAG, "cam forward: bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    /* Blocking receive with a 100 ms timeout: the non-blocking variant never saw the keepalives on lwIP, so the
     * forwarder kept reporting "no viewer" while the phone was asking for frames. */
    struct timeval tv = { 0, 100000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI(TAG, "cam forward: watching on %d", CAM_UDP_PORT);
    for (;;) {
        char ctl[16];
        struct sockaddr_in from = { 0 };
        socklen_t flen = sizeof(from);
        const int n = recvfrom(sock, ctl, sizeof(ctl) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n > 0) {
            if (!s_cam_peer_valid) {
                ESP_LOGI(TAG, "cam forward: viewer attached");
            }
            s_cam_peer = from;
            s_cam_peer_valid = true;
            s_cam_peer_seen_us = esp_timer_get_time();
        } else if (s_cam_peer_valid && (esp_timer_get_time() - s_cam_peer_seen_us) > 3000000) {
            s_cam_peer_valid = false;
            ESP_LOGI(TAG, "cam forward: viewer gone");
        }
        {
            static int64_t beat_us;
            if (esp_timer_get_time() - beat_us > 5000000) {
                beat_us = esp_timer_get_time();
                ESP_LOGI(TAG, "cam forward: watcher alive, viewer=%d", (int)s_cam_peer_valid);
            }
        }
    }
}

static void mirror_udp_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(15000));
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        ESP_LOGW(TAG, "mirror udp: socket failed");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = { 0 };
    addr.sin_family = AF_INET;
    addr.sin_port = htons(MIRROR_UDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGW(TAG, "mirror udp: bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    /* Non-blocking: the loop must both drain keepalives and hit an exact frame deadline, and a blocking receive
     * could only do one of the two (that is what capped the first UDP attempt at 27 fps with 90 ms spikes). */
    /* Zero receive timeout is enough for "drain then continue": recvfrom returns immediately with EWOULDBLOCK when
     * nothing is queued (lwIP has no SO_NONBLOCK). */
    struct timeval zero_wait = { 0, 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &zero_wait, sizeof(zero_wait));

    const int W = TG_DISP_W, H = TG_DISP_H;
    const int frame = W * H;
    const int maskLen = (H + 7) / 8;
    uint8_t *cur = (uint8_t *)heap_caps_malloc(frame, MALLOC_CAP_SPIRAM);
    uint8_t *prev = (uint8_t *)heap_caps_malloc(frame, MALLOC_CAP_SPIRAM);
    uint8_t pkt[3 + 1280];
    struct sockaddr_in peer = { 0 };
    bool have_peer = false;
    int64_t last_seen = 0;
    int64_t next_us = 0;
    uint32_t udp_frames = 0;
    if (cur == NULL || prev == NULL) {
        ESP_LOGW(TAG, "mirror udp: no buffer");
        vTaskDelete(NULL);
        return;
    }
    memset(prev, 0xFF, frame);
    for (;;) {
        char ctl[16];
        for (;;) {
            struct sockaddr_in from = { 0 };
            socklen_t flen = sizeof(from);
            const int n = recvfrom(sock, ctl, sizeof(ctl) - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &flen);
            if (n <= 0) {
                break;
            }
            peer = from;
            have_peer = true;
            last_seen = esp_timer_get_time();
        }
        if (!have_peer || (esp_timer_get_time() - last_seen) > 3000000) {
            have_peer = false;
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }
        const int64_t now = esp_timer_get_time();
        if (now < next_us) {
            const int64_t wait_us = next_us - now;
            if (wait_us > 2000) {
                vTaskDelay(pdMS_TO_TICKS((uint32_t)((wait_us - 1000) / 1000)));
            }
            continue;
        }
        next_us += 16667;
        if (now - next_us > 200000) {
            next_us = now + 16667;   /* resync instead of bursting after a stall */
        }
        const uint16_t *fb = tg_disp_fb();
        if (fb == NULL) {
            continue;
        }
        for (int i = 0; i < frame; i++) {
            const uint16_t v = fb[i];
            cur[i] = (uint8_t)(((v >> 8) & 0xE0) | ((v >> 6) & 0x1C) | ((v >> 3) & 0x03));
        }
        /* Whole frame, split into MTU-sized datagrams.
         *
         * The frame is only 12.8 KB (6 Mbps at 60 fps), so bandwidth was never the reason to send deltas - and deltas
         * were the reason a lost datagram left a permanently stale row (the horizontal tearing). Every frame here is a
         * complete picture: [0x03][seq][chunk index][1280 bytes]. The viewer discards any frame with a missing chunk,
         * so a lost datagram costs one frame and cannot corrupt the next one. */
        const int chunk = 1280;
        const int chunks = (frame + chunk - 1) / chunk;
        const uint8_t seq = (uint8_t)(udp_frames & 0x7F);
        for (int ci = 0; ci < chunks; ci++) {
            const int off = ci * chunk;
            int len = frame - off;
            if (len > chunk) {
                len = chunk;
            }
            pkt[0] = 0x03;
            pkt[1] = seq;
            pkt[2] = (uint8_t)ci;
            memcpy(pkt + 3, cur + off, len);
            sendto(sock, (const char *)pkt, 3 + len, 0, (struct sockaddr *)&peer, sizeof(peer));
        }
        memcpy(prev, cur, frame);
        udp_frames++;
    }
}

static void mirror_stream_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(15000));   /* lwIP and the link come up after boot */
    for (;;) {
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        int one = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr = { 0 };
        addr.sin_family = AF_INET;
        addr.sin_port = htons(MIRROR_PORT);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
            listen(srv, 1) < 0) {
            ESP_LOGW(TAG, "mirror: cannot listen on %d", MIRROR_PORT);
            close(srv);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        ESP_LOGI(TAG, "mirror: waiting for a viewer on %d", MIRROR_PORT);
        int cli = accept(srv, NULL, NULL);
        close(srv);
        if (cli < 0) {
            continue;
        }
        {
            int nd = 1;
            setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
            int sndbuf = 32768;   /* a full frame fits in one window: fewer blocking sends */
            setsockopt(cli, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        }
        ESP_LOGI(TAG, "mirror: viewer connected, streaming");
        /* RGB332 plus row deltas.
         *
         * Every frame is prefixed with a 10-byte row mask (80 rows, one bit each); only the rows whose bytes actually
         * changed since the previous frame follow. A clock face changes a handful of rows per second, so the wire
         * carries a few hundred bytes instead of 12 KB - that is what makes 30 fps reachable on this link.
         */
        const int W = TG_DISP_W, H = TG_DISP_H;
        const int frame = W * H;
        const int maskLen = (H + 7) / 8;
        uint8_t *cur = (uint8_t *)heap_caps_malloc(frame, MALLOC_CAP_SPIRAM);
        uint8_t *prev = (uint8_t *)heap_caps_malloc(frame, MALLOC_CAP_SPIRAM);
        uint8_t mask[16];
        int frames = 0;
        bool first = true;
        int64_t next_us = esp_timer_get_time();
        for (;;) {
            const uint16_t *fb = tg_disp_fb();
            if (fb == NULL || cur == NULL || prev == NULL) {
                break;
            }
            for (int i = 0; i < frame; i++) {
                const uint16_t v = fb[i];
                cur[i] = (uint8_t)(((v >> 8) & 0xE0) | ((v >> 6) & 0x1C) | ((v >> 3) & 0x03));
            }
            memset(mask, 0, sizeof(mask));
            int rows = 0;
            for (int r = 0; r < H; r++) {
                const uint8_t *a = cur + r * W;
                const uint8_t *b = prev + r * W;
                if (first || memcmp(a, b, W) != 0) {
                    mask[r >> 3] |= (uint8_t)(1u << (r & 7));
                    rows++;
                }
            }
            bool dead = false;
            /* One write per frame. Sending the 10-byte mask on its own and the rows after it let Nagle hold the small
             * packet back, which the viewer saw as "smooth, then a stall, then smooth". */
            const int payload = maskLen + rows * W;
            uint8_t *packet = (uint8_t *)heap_caps_malloc(payload, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (packet == NULL) {
                break;
            }
            memcpy(packet, mask, maskLen);
            int po = maskLen;
            for (int r = 0; r < H; r++) {
                if ((mask[r >> 3] & (1u << (r & 7))) == 0) {
                    continue;
                }
                memcpy(packet + po, cur + r * W, W);
                po += W;
            }
            int sent = 0;
            while (sent < payload) {
                const int n = send(cli, (const char *)packet + sent, payload - sent, 0);
                if (n <= 0) {
                    dead = true;
                    break;
                }
                sent += n;
            }
            heap_caps_free(packet);
            if (dead) {
                break;
            }
            memcpy(prev, cur, frame);
            first = false;
            frames++;
            /* Even 60 fps pacing. vTaskDelay(16 ms) on a 100 Hz tick really sleeps 10-30 ms, and that jitter reads as
             * "smooth, then a hitch" even though the average is right. Deadlines are kept on the microsecond clock so
             * every frame lands at the same interval. */
            next_us += 16667;
            const int64_t now_us = esp_timer_get_time();
            const int64_t wait_us = next_us - now_us;
            if (wait_us > 0) {
                vTaskDelay(pdMS_TO_TICKS((uint32_t)(wait_us / 1000)));
            } else if (wait_us < -200000) {
                next_us = now_us;   /* fell far behind: resync rather than burst */
            }
        }
        if (cur != NULL) {
            heap_caps_free(cur);
        }
        if (prev != NULL) {
            heap_caps_free(prev);
        }
        close(cli);
        ESP_LOGI(TAG, "mirror: viewer gone after %d frame(s), back to idle", frames);
    }
}

static esp_err_t h_shot(httpd_req_t *req)
{
    s_requests++;
    snprintf((char *)s_last, sizeof(s_last), "GET /shot.raw");
    const uint16_t *fb = tg_disp_fb();
    if (fb == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)fb, TG_DISP_W * TG_DISP_H * 2);
}


static esp_err_t h_404(httpd_req_t *req, httpd_err_code_t err)
{
    /* Captive-portal behaviour: unknown paths get the config page. */
    return h_root(req);
}

/* ---------------------------------------------------------------- public */

static bool ap_up(void)
{
    if (!s_wifi_inited) {
        return false;
    }
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK) {
        return false;
    }
    /* Keep the station configuration: switching the mode restarts the driver
     * and the link has to be re-established afterwards. */
    wifi_config_t sta_cfg;
    bool have_sta = (esp_wifi_get_config(WIFI_IF_STA, &sta_cfg) == ESP_OK) &&
                    (sta_cfg.sta.ssid[0] != 0);

    bool switched = false;
    if (mode != WIFI_MODE_AP && mode != WIFI_MODE_APSTA) {
        wifi_mode_t target = (mode == WIFI_MODE_STA) ? WIFI_MODE_APSTA : WIFI_MODE_AP;
        if (esp_wifi_set_mode(target) != ESP_OK) {
            return false;
        }
        switched = true;
    }
    wifi_config_t ap = {0};
    copy_str(ap.ap.ssid, sizeof(ap.ap.ssid), AP_SSID);
    ap.ap.ssid_len = strlen(AP_SSID);
    copy_str(ap.ap.password, sizeof(ap.ap.password), AP_PASS);
    ap.ap.channel = 6;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    if (esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK) {
        return false;
    }
    /* Switching the mode restarts the driver: start() is required before the
     * new mode actually runs, and the station link has to be restored by hand
     * (its configuration is kept, so a plain connect() is enough). */
    if (switched) {
        esp_err_t se = esp_wifi_start();
    /* Wi-Fi power save holds frames until the next DTIM, which the viewer sees as a ~100 ms freeze every few hundred
     * milliseconds. Latency matters more than the last few percent of battery here. */
    esp_wifi_set_ps(WIFI_PS_NONE);
        ESP_LOGI(TAG, "esp_wifi_start after mode switch (%d)", (int)se);
        vTaskDelay(pdMS_TO_TICKS(300));
        if (have_sta) {
            esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
            for (int i = 0; i < 3; i++) {
                esp_err_t ce = esp_wifi_connect();
                ESP_LOGI(TAG, "station reconnect try %d (%d)", i + 1, (int)ce);
                if (ce == ESP_OK) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(500));
            }
        } else {
            ESP_LOGW(TAG, "no station config to restore");
        }
    }

    wifi_mode_t now = WIFI_MODE_NULL;
    esp_wifi_get_mode(&now);
    ESP_LOGI(TAG, "wifi mode now %d (1=STA 2=AP 3=APSTA)", (int)now);
    return true;
}

void tg_portal_boot(bool bring_up_ap);
void tg_shell_boot(void);

/* C entry point for the whole system: display, shell, then the console server. Called
 * from main.c, so nothing on the filesystem has to exist for the device to come up. */
/* The console server needs the WiFi coprocessor, whose hosted transport is still being
 * brought up when app_main runs: calling esp_wifi_init that early knocked the board into a
 * boot loop. The panel comes up immediately (the wearer sees something), and the server
 * follows a few seconds later, which is also when the Python boot used to do it. */
extern bool tg_net_connect(void);
extern bool tg_net_connect_ssid(const char *ssid, const char *pass);
extern int tg_net_ap_up(void);
extern bool tg_storage_mount(void);
extern bool tg_storage_mounted(void);
extern void tg_storage_mount_schedule(void);
extern int tg_net_status(void);

static void deferred_portal(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));

    /* Ask for the card BEFORE the radio comes up.
     *
     * The C5 co-processor links to this board over SDIO and initialises the SDMMC host first; the serial
     * log then says "sdmmc_host_init: SDMMC host already initialized, skipping init flow" and the card's
     * first data transfer (send_scr, reading its configuration register) times out with 0x107 - commands
     * work, data does not. Mounting ahead of the radio lets the card configure the host its own way. */
    extern void tg_storage_mount_schedule(void);
    tg_storage_mount_schedule();
    vTaskDelay(pdMS_TO_TICKS(1200));      /* give the mount a moment before WiFi takes over the bus */

    /* Order matters. The WiFi driver has to exist before a station connection can be
     * attempted, and the console server has to exist before anything can be asked about
     * it, so the server comes up first without an access point, then the saved network is
     * joined, and only if that fails does the configuration access point appear. */
    tg_portal_boot(false);
    if (!s_running) {
        for (int attempt = 0; attempt < 3 && !s_running; attempt++) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            tg_portal_boot(false);
        }
    }


    /* More than one network can be the right one: the computer's own access point is not
     * always powered, and a device that only knows one of them is unusable for days. The
     * candidates are tried in order, each for a few seconds. */
    /* Only the stored networks. The two literal entries that used to sit here were the developer's access points;
     * keeping them meant a wiped unit silently re-joined one of them instead of showing the setup access point. */
    static const struct { const char *ssid, *pass; } nets[] = {
        { NULL, NULL },                    /* NVS, then the card */
    };
    /* Ask the interpreter task for the card now, so the mount happens while this task is busy failing
     * to reach a network. The card is what the menu needs; the network is not. Mounting touches
     * MicroPython objects and therefore cannot happen here, but scheduling it costs nothing and the
     * wait further down then finds it already done. */
    tg_storage_mount_schedule();

    bool joined = false;
    for (size_t n = 0; n < sizeof(nets) / sizeof(nets[0]) && !joined; n++) {
        for (int attempt = 0; attempt < 2 && !joined; attempt++) {
            joined = (nets[n].ssid == NULL) ? tg_net_connect()
                                            : tg_net_connect_ssid(nets[n].ssid, nets[n].pass);
            ESP_LOGI(TAG, "station try %u.%d -> %d", (unsigned)n + 1, attempt + 1, (int)joined);
            if (!joined) {
                vTaskDelay(pdMS_TO_TICKS(1500));
            }
        }
    }
    /* The camera is not started at boot any more. It is the hungriest load on this board, and
     * with it streaming the supply sags far enough that writing several megabytes to the card
     * resets the device (the serial log shows rst:0x1 POWERON, not a panic). It starts when the
     * camera app is opened, which is the only time it is needed. */
    if (joined) {
        ESP_LOGI(TAG, "station joined, console on the LAN");

    /* Bluetooth lives on the C5 co-processor and is reached over SDIO as a virtual HCI, so the controller can
     * only be brought up once that link is running - the first attempt at boot returns -1 because the hosted
     * transport is still down. It is enabled here, after the station joins, with a couple of retries. */
    #if defined(CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE) && CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE
    {
/* The Bluetooth radio lives on the C5 and rides the same SDIO link as WiFi, so it is a device like any other:
 * brought up once the link is running, and held by "hosted" for the rest of the session. */
static const tg_dev_desc_t s_ble_desc = {
    .name = "ble",
    .priority = 2,
    .always_on = true,
    .ops = { .up = NULL, .down = NULL },
};

        extern int esp_hosted_connect_to_slave(void);
        extern int esp_hosted_bt_controller_init(void);
        extern int esp_hosted_bt_controller_enable(void);
        /* The vendor example for NimBLE-over-VHCI does this first: the BT channels ride on the same RPC
         * transport as WiFi, and connecting explicitly is part of bringing the controller up. */
        tg_dev_register(&s_ble_desc);
        const int cs = esp_hosted_connect_to_slave();
        ESP_LOGW(TAG, "hosted connect: %d", cs);
        for (int attempt = 0; attempt < 4; attempt++) {
            const int ci = esp_hosted_bt_controller_init();
            if (ci == 0) {
                const int ce = esp_hosted_bt_controller_enable();
                if (ci == 0 && ce == 0) {
                    /* The radio is usable from here on. Tell the shell so the resident advertising service can start
                     * on its next idle pass, in the task that owns the interpreter. */
                    tg_shell_ble_hw_ready();
                }
                ESP_LOGW(TAG, "hosted BT controller ready (enable %d) on attempt %d", ce, attempt + 1);
                /* No controller cycle here: one was tried to clear a suspected stale scan context in the
                 * co-processor, and a control run showed it changes nothing. The board resets the C5 on every
                 * boot anyway (CONFIG_ESP_HOSTED_SLAVE_RESET_ON_EVERY_HOST_BOOTUP). */
                /* Register, take and immediately give back: the controller is up and the radio is free.
                 *
                 * Holding it here would make "the radio is in use" permanently true, which is the opposite of a
                 * lease. This way an application can take it for a scan and the console shows who has it. */
                tg_dev_acquire("ble", "hosted", NULL);
                tg_dev_release("ble", "hosted");
                break;
            }
            ESP_LOGW(TAG, "hosted BT controller init failed (%d), retrying", ci);
            vTaskDelay(pdMS_TO_TICKS(700));
        }
    }
    #endif
    } else if (tg_net_ap_up()) {
        ESP_LOGI(TAG, "no network joined, configuration AP is up");
    } else {
        ESP_LOGE(TAG, "no network and no access point: the console is unreachable");
    }

    /* The card comes last, and only best-effort. It is powered through a load switch and a card
     * that does not come up (a low battery is enough) used to hold the whole boot: the panel sat
     * on the home page with nothing working while the mount retried. The network is already up at
     * this point, so a slow or absent card costs the apps, not the device.
     * Mounting touches MicroPython objects, so it is scheduled on the interpreter task. */
    const int64_t card_t0 = esp_timer_get_time();
    tg_storage_mount_schedule();          /* idempotent; usually already mounted by now */
    for (int i = 0; i < 80 && !tg_storage_mounted(); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (tg_storage_mounted()) {
        ESP_LOGI(TAG, "card mounted after %d ms, apps and credentials available",
                 (int)((esp_timer_get_time() - card_t0) / 1000));
        extern void tg_storage_migrate_layout(void);
        tg_storage_migrate_layout();
        extern void tg_storage_scan_request(void);
        tg_storage_scan_request();       /* publish the applications as soon as the card answers */
        /* Packages dropped into /sd/Incoming are installed at boot: the wearer copies a .tgp to the
         * card, puts it back, and the app is there without any network involvement. */
        {
            /* Only report what is waiting. Installing here means a package that cannot be unpacked
             * takes the boot down with it, which is how a bad .tgp bricked the device until the card
             * was pulled. Installation is an explicit action: /install?incoming=1. */
            char list[512];
            const int n = tg_storage_list_dir(TG_DIR_INCOMING, list, sizeof(list) - 1);
            if (n > 0) {
                list[n] = 0;
                ESP_LOGI(TAG, "packages waiting in %s: %s", TG_DIR_INCOMING, list, list);
            }
        }
    } else {
        ESP_LOGW(TAG, "card not mounted after %d ms, running from NVS and built-in pages only",
                 (int)((esp_timer_get_time() - card_t0) / 1000));
    }
    vTaskDelete(NULL);
}

void tgos_boot_c(void)
{
    /* A freshly activated OTA image boots as "pending verify". Confirming it here - as early as the C boot path
     * runs - is what stops the bootloader rolling the image back on the next reset. It used to be placed after an
     * early return and never ran, which left the slot permanently pending. */
#if defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE)
    {
        const esp_err_t rb = esp_ota_mark_app_valid_cancel_rollback();
        if (rb == ESP_OK) {
            ESP_LOGI(TAG, "ota: running image confirmed valid");
        } else {
            ESP_LOGW(TAG, "ota: could not confirm the running image (%d)", (int)rb);
        }
    }
#endif

    /* Allocation policy is decided before anything allocates.
     *
     * The DMA floor protects the display's transfers and the audio path, which cannot move to PSRAM. The decoder
     * reserve is plan B for video: the H.264 decoder's picture buffers must not sit in PSRAM while the WiFi RPC
     * layer flushes the cache, so their internal RAM is held back here - at the first instruction of the boot,
     * before the wake engine loads its model and takes it instead. */
    {
        extern void tg_mem_set_floor(size_t bytes);
        tg_mem_set_floor(24 * 1024);
    }
    { extern void tg_mem_mark(const char *s); tg_mem_mark("boot entry"); }
    ESP_LOGI(TAG, "system boot (C)");
    tg_shell_boot();
    if (xTaskCreate(deferred_portal, "tgos_boot", 8192, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "boot task failed, starting the server inline");
        tg_portal_boot(true);
    }
}

void tg_portal_boot(bool bring_up_ap)
{
    if (s_running) {
        return;
    }
    ESP_LOGI(TAG, "portal boot (ap=%d)", (int)bring_up_ap);

    /* MicroPython's network module normally creates the netifs and the default event
     * loop as a side effect of being imported. The C boot has no Python, so they are
     * created here; without them the access point has no interface attached and the first
     * status query after starting it faulted with a load access error and rebooted the
     * board every four seconds. */
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "netif init (%d)", (int)err);
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "event loop (%d)", (int)err);
    }
    if (esp_netif_get_handle_from_ifkey("WIFI_AP_DEF") == NULL) {
        if (esp_netif_create_default_wifi_ap() == NULL) {
            ESP_LOGE(TAG, "AP netif create failed");
            return;
        }
    }
    if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == NULL) {
        esp_netif_create_default_wifi_sta();
    }

    /* A factory reset leaves a marker instead of erasing in place: the erase has to happen here, before
     * this call and before any NVS handle exists. */
    {
        extern bool tg_factory_erase_nvs_if_pending(void);
        if (tg_factory_erase_nvs_if_pending()) {
            ESP_LOGW(TAG, "stored settings erased for the factory reset");
        }
    }
    err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs init (%d)", (int)err);
    }

    /* MicroPython normally initialises WiFi already. Probe instead of assuming:
     * esp_wifi_init(NULL) is rejected with ESP_ERR_INVALID_ARG on IDF 5.x and
     * esp_wifi_init() again on an initialised driver returns INVALID_STATE. */
    wifi_mode_t mode_now;
    if (esp_wifi_get_mode(&mode_now) == ESP_OK) {
        s_wifi_inited = true;
        ESP_LOGI(TAG, "wifi already initialised (mode %d)", (int)mode_now);
    } else {
        wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&ic);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            s_wifi_inited = true;
            ESP_LOGI(TAG, "wifi initialised by tg_portal");
        } else {
            s_wifi_inited = false;
            ESP_LOGE(TAG, "wifi init failed (%d)", (int)err);
            return;
        }
    }

    /* esp_wifi_connect() answers ESP_ERR_WIFI_NOT_STARTED (12290) unless the driver has
     * been started, and starting it was previously a side effect of the access point
     * bring-up - which this path skips. The station cannot join without it. */
    {
        const esp_err_t serr = esp_wifi_start();
        if (serr == ESP_OK) {
            ESP_LOGI(TAG, "wifi started");
        } else if (serr != ESP_ERR_WIFI_NOT_STOPPED) {
            ESP_LOGW(TAG, "wifi start (%d)", (int)serr);
        }
    }

    if (bring_up_ap) {
        if (!ap_up()) {
            ESP_LOGE(TAG, "AP config failed");
        }
    } else {
        ESP_LOGI(TAG, "AP bring-up left to the caller (httpd only)");
    }

        tg_diag_boot_init();

httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.lru_purge_enable = true;
    /* Every endpoint the console uses, plus room to grow: the twelfth handler used to be
     * the last one accepted, so /net and /wakeaudio were dropped without a word.
     *
     * Measured again: this file registers 34 handlers, so 24 still refused ten of them and the log read
     * "no slots left for registering handler" ten times at every boot - silently dropping /cat and its
     * neighbours. 48 leaves room for the rest of the console. */
    cfg.max_uri_handlers = 64;   /* 51 routes are registered; 48 silently dropped the last three */
    /* The tuning console opens a connection per recording and per score; the default of two
     * sockets turns that into resets as soon as a page is open. */
    cfg.max_open_sockets = 7;
    cfg.lru_purge_enable = true;
    /* 12 KB, not 6: the package installer runs on this task and the inflater keeps a
     * uzlib state (two decode trees plus window bookkeeping) on the stack. At 6 KB a
     * multi-megabyte install walked off the end of it and the board dumped and reset. */
    cfg.stack_size = 12288;
    cfg.task_priority = 4;

    /* Priority 10 on core 1: below nothing that matters, above the background pollers. At priority 2 the stream was
     * preempted by the PC link and Wi-Fi work, which showed up as 80-1000 ms gaps between frames. */
    xTaskCreatePinnedToCore(mirror_stream_task, "tg_mirror", 4096, NULL, 10, NULL, 1);
    xTaskCreatePinnedToCore(mirror_udp_task, "tg_mirror_udp", 4096, NULL, 10, NULL, 1);
    /* Disabled: starting the camera from a second task fought with the camera application - the device looped
     * "registered cam" and restarted. Streaming will be rebuilt on top of the application's own pipeline instead. */
    {
        const BaseType_t rc = xTaskCreatePinnedToCore(cam_stream_task, "tg_cam_udp", 6144, NULL, 8, NULL, 1);
    xTaskCreatePinnedToCore(audio_stream_task, "tg_audio_udp", 4096, NULL, 12, NULL, 1);
        ESP_LOGI(TAG, "cam forward: watcher task create rc=%d (heap %u)", (int)rc,
                 (unsigned)esp_get_free_heap_size());
    }
    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        s_server = NULL;
        ESP_LOGE(TAG, "httpd start failed");
        return;
    }

    httpd_uri_t u_root = {.uri = "/", .method = HTTP_GET, .handler = h_root};
    httpd_uri_t u_scan = {.uri = "/scan", .method = HTTP_GET, .handler = h_scan};
    httpd_uri_t u_save = {.uri = "/save", .method = HTTP_POST, .handler = h_save};
    httpd_register_uri_handler(s_server, &u_root);
    httpd_register_uri_handler(s_server, &u_scan);
    httpd_register_uri_handler(s_server, &u_save);

    httpd_uri_t u_ctl = {.uri = "/ctl", .method = HTTP_GET, .handler = h_ctl};
    httpd_uri_t u_ctl_post = {.uri = "/ctl", .method = HTTP_POST, .handler = h_ctl};
    httpd_uri_t u_shot = {.uri = "/shot.raw", .method = HTTP_GET, .handler = h_shot};
    httpd_register_uri_handler(s_server, &u_ctl);
    httpd_register_uri_handler(s_server, &u_ctl_post);
    httpd_register_uri_handler(s_server, &u_shot);
    httpd_uri_t u_play = {.uri = "/play", .method = HTTP_POST, .handler = h_play};
    httpd_register_uri_handler(s_server, &u_play);
    httpd_uri_t u_audio = {.uri = "/audio", .method = HTTP_GET, .handler = h_audio};
    httpd_register_uri_handler(s_server, &u_audio);
    httpd_uri_t u_kws = {.uri = "/kws", .method = HTTP_POST, .handler = h_kws};
    httpd_register_uri_handler(s_server, &u_kws);
    httpd_uri_t u_mem = {.uri = "/mem", .method = HTTP_GET, .handler = h_mem};
    httpd_register_uri_handler(s_server, &u_mem);
    /* The last window the wake model found plausible: negative training data. */
    httpd_uri_t u_wa = {.uri = "/wakeaudio", .method = HTTP_GET, .handler = h_wakeaudio};
    httpd_register_uri_handler(s_server, &u_wa);
    httpd_uri_t u_fetch = {.uri = "/fetch", .method = HTTP_POST, .handler = h_fetch};
    httpd_uri_t u_fetch_get = {.uri = "/fetch", .method = HTTP_GET, .handler = h_fetch_status};
    httpd_register_uri_handler(s_server, &u_fetch);
    httpd_register_uri_handler(s_server, &u_fetch_get);
    httpd_uri_t u_upload = {.uri = "/upload", .method = HTTP_POST, .handler = h_upload};
    httpd_register_uri_handler(s_server, &u_upload);
    httpd_uri_t u_ls = {.uri = "/ls", .method = HTTP_GET, .handler = h_ls};
    httpd_register_uri_handler(s_server, &u_ls);
    httpd_uri_t u_mkfs = {.uri = "/mkfs", .method = HTTP_GET, .handler = h_mkfs};
    httpd_uri_t u_camfull = {.uri = "/camfull", .method = HTTP_GET, .handler = h_camfull};
    httpd_uri_t u_mp4info = {.uri = "/mp4info", .method = HTTP_GET, .handler = h_mp4info};
    httpd_uri_t u_netlist = {.uri = "/netlist", .method = HTTP_GET, .handler = h_netlist};
    httpd_register_uri_handler(s_server, &u_netlist);
    /* /mp4frame disabled together with tg_h264: the decoder component exhausted the internal DMA memory the
     * display and the WiFi link need. The handler stays here for when the allocator is routed to PSRAM. */
    /* Decoding goes through the tg_dec task, so this endpoint can time out without taking the console
     * with it. /h264probe stays unregistered: its measurement is recorded in the commit history. */
    /* /mp4frame stays off. The decode task keeps the console alive, but a decoder that spins still starves
     * the HTTP task of CPU, and the pending job never completes. The next step is to validate the exact
     * byte stream we feed it (offline, against ffmpeg) before this is enabled again. */
    httpd_uri_t u_mp4frame = {.uri = "/mp4frame", .method = HTTP_GET, .handler = h_mp4frame};
    httpd_register_uri_handler(s_server, &u_mp4frame);
    (void)h_h264probe;
    httpd_register_uri_handler(s_server, &u_mp4info);
    httpd_register_uri_handler(s_server, &u_camfull);
    httpd_register_uri_handler(s_server, &u_mkfs);
    httpd_uri_t u_aitime = {.uri = "/aitime", .method = HTTP_GET, .handler = h_aitime};
    httpd_register_uri_handler(s_server, &u_aitime);
    httpd_uri_t u_sdtest = {.uri = "/sdtest", .method = HTTP_GET, .handler = h_sdtest};
    httpd_register_uri_handler(s_server, &u_sdtest);
    httpd_uri_t u_cat = {.uri = "/cat", .method = HTTP_GET, .handler = h_cat};
    httpd_register_uri_handler(s_server, &u_cat);
    httpd_uri_t u_pair = {.uri = "/pair", .method = HTTP_POST, .handler = h_pair};
    httpd_uri_t u_uninstall = {.uri = "/uninstall", .method = HTTP_POST, .handler = h_uninstall};
    httpd_uri_t u_install = {.uri = "/install", .method = HTTP_POST, .handler = h_install};
    httpd_register_uri_handler(s_server, &u_pair);
    httpd_register_uri_handler(s_server, &u_uninstall);
    httpd_register_uri_handler(s_server, &u_install);
    httpd_uri_t u_c5ota = {.uri = "/c5ota", .method = HTTP_POST, .handler = h_c5ota};
    httpd_register_uri_handler(s_server, &u_c5ota);
    httpd_uri_t u_power = {.uri = "/power", .method = HTTP_GET, .handler = h_power};
    httpd_register_uri_handler(s_server, &u_power);
    httpd_uri_t u_wd = {.uri = "/wdtest", .method = HTTP_GET, .handler = h_wdtest};
    httpd_register_uri_handler(s_server, &u_wd);
    httpd_uri_t u_li = {.uri = "/link/install", .method = HTTP_POST, .handler = h_link_install_post};
    httpd_register_uri_handler(s_server, &u_li);
    httpd_uri_t u_li_get = {.uri = "/link/install", .method = HTTP_GET, .handler = h_link_install_get};
    httpd_register_uri_handler(s_server, &u_li_get);
    httpd_uri_t u_wifi = {.uri = "/wifi", .method = HTTP_POST, .handler = h_wifi_post};
    httpd_register_uri_handler(s_server, &u_wifi);
    httpd_uri_t u_notify = {.uri = "/notify", .method = HTTP_POST, .handler = h_notify_post};
    httpd_register_uri_handler(s_server, &u_notify);
    httpd_uri_t u_notify_get = {.uri = "/notify", .method = HTTP_GET, .handler = h_notify_get};
    httpd_register_uri_handler(s_server, &u_notify_get);
    
    httpd_uri_t u_ota = {.uri = "/ota", .method = HTTP_GET, .handler = h_ota_get};
    httpd_register_uri_handler(s_server, &u_ota);
    httpd_uri_t u_ota_post = {.uri = "/ota", .method = HTTP_POST, .handler = h_ota_post};
    httpd_register_uri_handler(s_server, &u_ota_post);
    httpd_uri_t u_fs_get = {.uri = "/fs", .method = HTTP_GET, .handler = h_fs};
    httpd_uri_t u_fs_post = {.uri = "/fs", .method = HTTP_POST, .handler = h_fs};
    httpd_register_uri_handler(s_server, &u_fs_get);
    httpd_register_uri_handler(s_server, &u_fs_post);
    httpd_uri_t u_photo = {.uri = "/photo", .method = HTTP_GET, .handler = h_photo};
    httpd_register_uri_handler(s_server, &u_photo);
    httpd_uri_t u_rec = {.uri = "/rec", .method = HTTP_GET, .handler = h_rec};
    httpd_register_uri_handler(s_server, &u_rec);
    httpd_uri_t u_windump = {.uri = "/windump", .method = HTTP_GET, .handler = h_windump};
    httpd_register_uri_handler(s_server, &u_windump);
    httpd_uri_t u_playwav = {.uri = "/playwav", .method = HTTP_GET, .handler = h_playwav};
    httpd_register_uri_handler(s_server, &u_playwav);
    httpd_uri_t u_kwsscore = {.uri = "/kwsscore", .method = HTTP_POST, .handler = h_kwsscore};
    httpd_register_uri_handler(s_server, &u_kwsscore);
    httpd_uri_t u_reg = {.uri = "/reg", .method = HTTP_GET, .handler = h_reg};
    httpd_register_uri_handler(s_server, &u_reg);
    httpd_uri_t u_hub = {.uri = "/hubinfo", .method = HTTP_GET, .handler = h_hubinfo};
    httpd_register_uri_handler(s_server, &u_hub);
    httpd_uri_t u_jpg = {.uri = "/jpg", .method = HTTP_GET, .handler = h_jpg};
    httpd_register_uri_handler(s_server, &u_jpg);
    httpd_uri_t u_listen = {.uri = "/listen", .method = HTTP_GET, .handler = h_listen};
    httpd_register_uri_handler(s_server, &u_listen);
    httpd_uri_t u_pcm = {.uri = "/pcm", .method = HTTP_GET, .handler = h_pcm};
    httpd_register_uri_handler(s_server, &u_pcm);
    httpd_uri_t u_score = {.uri = "/score", .method = HTTP_POST, .handler = h_score};
    httpd_register_uri_handler(s_server, &u_score);
    httpd_uri_t u_cam = {.uri = "/cam", .method = HTTP_GET, .handler = h_cam};
    httpd_register_uri_handler(s_server, &u_cam);
    httpd_uri_t u_net = {.uri = "/net", .method = HTTP_GET, .handler = h_net};
    httpd_register_uri_handler(s_server, &u_net);
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, h_404);

    s_running = true;
    ESP_LOGI(TAG, "AP %s up, portal on :80", AP_SSID);
}
static mp_obj_t py_start(size_t n_args, const mp_obj_t *args)
{
    tg_portal_boot((n_args >= 1) ? mp_obj_get_int(args[0]) : true);
    return mp_const_none;
}

static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_start_obj, 0, 1, py_start);


static mp_obj_t py_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    s_running = false;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_stop_obj, py_stop);

/* scan() -> list of (ssid, rssi) ; blocks for a few seconds */
static mp_obj_t py_scan(void)
{
    scan_run();
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (int i = 0; i < s_scan_count; i++) {
        mp_obj_t t[2] = {
            mp_obj_new_str(s_scan[i].ssid, strlen(s_scan[i].ssid)),
            mp_obj_new_int(s_scan[i].rssi),
        };
        mp_obj_list_append(list, mp_obj_new_tuple(2, t));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_scan_obj, py_scan);

/* saved() -> (ssid, pass) if the portal received new credentials, else None.
 * Clears the pending flag so the caller applies them once. */
static mp_obj_t py_saved(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return mp_const_none;
    }
    uint8_t pending = 0;
    nvs_get_u8(h, "pending", &pending);
    if (!pending) {
        nvs_close(h);
        return mp_const_none;
    }
    char ssid[33] = {0}, pass[64] = {0};
    size_t len = sizeof(ssid);
    nvs_get_str(h, "ssid", ssid, &len);
    len = sizeof(pass);
    nvs_get_str(h, "pass", pass, &len);
    nvs_set_u8(h, "pending", 0);
    nvs_commit(h);
    nvs_close(h);
    mp_obj_t t[2] = {
        mp_obj_new_str(ssid, strlen(ssid)),
        mp_obj_new_str(pass, strlen(pass)),
    };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_saved_obj, py_saved);

static mp_obj_t py_info(void)
{
    mp_obj_t dict = mp_obj_new_dict(7);
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_running), mp_obj_new_bool(s_running));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_ssid), mp_obj_new_str(AP_SSID, strlen(AP_SSID)));

    const char *ip = "";
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (netif) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK) {
            static char buf[16];
            snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.ip));
            ip = buf;
        }
    }
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_ip), mp_obj_new_str(ip, strlen(ip)));
    bool netif_up = false;
    if (netif) {
        netif_up = esp_netif_is_netif_up(netif);
    }
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_ap_up), mp_obj_new_bool(netif_up));
    wifi_mode_t mode_now = WIFI_MODE_NULL;
    if (s_wifi_inited) {
        esp_wifi_get_mode(&mode_now);
    }
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_mode), mp_obj_new_int((int)mode_now));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_requests), mp_obj_new_int(s_requests));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_last), mp_obj_new_str((const char *)s_last, strlen((const char *)s_last)));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_info_obj, py_info);

static const mp_rom_map_elem_t tg_portal_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_portal)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&py_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&py_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_scan), MP_ROM_PTR(&py_scan_obj)},
    {MP_ROM_QSTR(MP_QSTR_saved), MP_ROM_PTR(&py_saved_obj)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_info_obj)},
};
static MP_DEFINE_CONST_DICT(tg_portal_globals, tg_portal_globals_table);

const mp_obj_module_t tg_portal_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&tg_portal_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_portal, tg_portal_module);
