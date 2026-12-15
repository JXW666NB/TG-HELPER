/*
 * tg_net - station connection from the C side.
 *
 * The credentials come from the provisioning portal (NVS namespace tgportal),
 * so no Python is involved: boot.py used to run netcfg.connect() and a failure
 * there blocked the whole boot.
 *
 * connect() is asynchronous - it only starts the attempt and returns; the state
 * is reported through status(). The shell polls esp_wifi itself for the icon.
 */

#include "tg_net.h"
#include "../tg_storage/tg_storage.h"
#include "../tg_paths.h"
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "../tg_paths.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "lwip/ip4_addr.h"
#include "esp_netif.h"
#include "nvs.h"
#include "py/runtime.h"
#include "py/obj.h"

#define TG_NET_NS "tgportal"

/* Credentials compiled in as a last resort.

 * There are three places to learn the network: the portal writes NVS, the card carries
 * /sd/system/wifi.json, and this pair. It exists because the first two can both be empty at
 * the same time (a reformatted filesystem, a card that is not mounted yet), and a device
 * that cannot reach the network cannot be provisioned over it either. Change these two
 * lines to move it to another network. */
/* Empty on purpose. A compiled-in network made the unit reconnect to the developer's access point after every
 * wipe, so a device with no stored credentials still never offered the setup access point and the first-boot
 * provisioning flow could not be tested at all. With these empty, no credentials anywhere means the portal brings
 * up TGOS-Setup, which is what a fresh unit must do. */
#define TG_NET_DEFAULT_SSID ""
#define TG_NET_DEFAULT_PASS ""

static const char *TAG = "tg_net";
static volatile bool s_want_sta;   /* credentials set: keep the link up */

static volatile int s_state;   /* 0 idle/failed, 1 joined, 2 has an IP */

/* Ask the coprocessor once, not on every poll: rpc_wifi_sta_get_ap_info was being
 * called from the UI loop and flooded the log with 12303 failures. */
static void net_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_DISCONNECTED && s_want_sta) {
            ESP_LOGW(TAG, "station dropped, retrying");
            esp_wifi_connect();
        }
        if (id == WIFI_EVENT_STA_CONNECTED) {
            s_state = 1;
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            s_state = 0;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_state = 2;
    }
}


/* Pull "ssid": "..." and "pass"/"password": "..." out of the provisioning file.
 * The file is small and written by us, so a scan is enough - no JSON library, and
 * no dependency on the python netcfg module any more. */
static bool creds_from_card(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    FILE *f = fopen(TG_FILE_WIFI, "r");
    if (f == NULL) {
        return false;
    }
    char buf[512];
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;

    const char *keys[2] = { "\"ssid\"", "\"pass\"" };
    char *outs[2] = { ssid, pass };
    const size_t lens[2] = { ssid_len, pass_len };
    bool got = false;

    for (int k = 0; k < 2; k++) {
        const char *p = strstr(buf, keys[k]);
        if (p == NULL && k == 1) {
            p = strstr(buf, "\"password\"");
        }
        if (p == NULL) {
            continue;
        }
        p = strchr(p, ':');
        if (p == NULL) {
            continue;
        }
        p++;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '"') {
            continue;
        }
        p++;
        size_t i = 0;
        while (*p != 0 && *p != '"' && i + 1 < lens[k]) {
            outs[k][i++] = *p++;
        }
        outs[k][i] = 0;
        if (k == 0 && i > 0) {
            got = true;
        }
    }
    return got;
}



/* Band control. The C5 supports both bands, but the default band mode is 2.4 GHz
 * only, so a 5 GHz hotspot is invisible until this is set. The remote wrapper of
 * esp_wifi_remote forwards these calls to the coprocessor (idf_tag_v5.4+). */
/* Current primary channel: 36 and above means the link is on 5 GHz. */
int tg_net_channel(void)
{
    uint8_t primary = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&primary, &second) != ESP_OK) {
        return -1;
    }
    return (int)primary;
}

bool tg_net_set_band(int mode)   /* 0 = 2.4G only, 1 = 5G only, 2 = auto */
{
    wifi_band_mode_t m;
    switch (mode) {
        case 0: m = WIFI_BAND_MODE_2G_ONLY; break;
        case 1: m = WIFI_BAND_MODE_5G_ONLY; break;
        default: m = WIFI_BAND_MODE_AUTO; break;
    }
    const esp_err_t err = esp_wifi_set_band_mode(m);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_band_mode(%d) failed (%d)", mode, (int)err);
        return false;
    }
    ESP_LOGI(TAG, "band mode -> %d", mode);
    return true;
}

bool tg_net_set_country(const char *cc)
{
    const esp_err_t err = esp_wifi_set_country_code(cc, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "country %s failed (%d)", cc, (int)err);
        return false;
    }
    ESP_LOGI(TAG, "country -> %s", cc);
    return true;
}

int tg_net_get_band(void)
{
    wifi_band_mode_t m = WIFI_BAND_MODE_AUTO;
    if (esp_wifi_get_band_mode(&m) != ESP_OK) {
        return -1;
    }
    return (int)m;
}

/* Bring the provisioning AP up from C. Kept behind a boolean so boot.py can fall
 * back to network.WLAN if anything here is unavailable. */
int tg_net_ap_up(void)
{
    static bool netif_ready;
    if (!netif_ready) {
        esp_netif_init();
        esp_event_loop_create_default();
        netif_ready = true;
    }

    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK) {
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        if (esp_wifi_init(&init) != ESP_OK) {
            ESP_LOGE(TAG, "wifi init failed");
            return false;
        }
    }

    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap == NULL) {
        ap = esp_netif_create_default_wifi_ap();
    }

    /* MicroPython's active(True) leaves 192.168.4.1 and the DHCP server behind;
     * doing it from C means the address and the pool have to be set explicitly,
     * otherwise the portal listens on an interface with no usable IP. */
    esp_netif_dhcps_stop(ap);
    esp_netif_ip_info_t ip = {0};
    IP4_ADDR(&ip.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip.netmask, 255, 255, 255, 0);
    if (esp_netif_set_ip_info(ap, &ip) != ESP_OK) {
        ESP_LOGE(TAG, "ap ip set failed");
        return false;
    }
    esp_netif_dhcps_start(ap);

    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
        ESP_LOGE(TAG, "set_mode failed");
        return false;
    }

    /* boot.py no longer builds network.WLAN(STA_IF), so nothing creates the STA
     * netif: without it the station associates but its DHCP client never runs and
     * it never gets an address (measured: Connected, then no GOT_IP ever). */
    if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == NULL) {
        if (esp_netif_create_default_wifi_sta() == NULL) {
            ESP_LOGE(TAG, "sta netif create failed");
        } else {
            ESP_LOGI(TAG, "sta netif created (dhcp client)");
        }
    }

    wifi_config_t cfg = {0};
    const char *ssid = "TGOS-Setup";
    const char *pass = "tgos1234";
    memcpy(cfg.ap.ssid, ssid, strlen(ssid));
    cfg.ap.ssid_len = strlen(ssid);
    memcpy(cfg.ap.password, pass, strlen(pass));
    cfg.ap.channel = 1;
    cfg.ap.max_connection = 4;
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;

    if (esp_wifi_set_config(WIFI_IF_AP, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "ap config failed");
        return false;
    }
    if (esp_wifi_start() != ESP_OK && esp_wifi_get_mode(&mode) != ESP_OK) {
        ESP_LOGE(TAG, "ap start failed");
        return false;
    }
    ESP_LOGI(TAG, "AP %s up from C", ssid);
    return true;
}

static void net_store(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(TG_NET_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_commit(h);
    nvs_close(h);
}

/* 卡上的网络列表：/sd/System/wifi-list.json（数组）优先，退回 /sd/System/wifi.json（单条）。
 *
 * 顺序即优先级。手机 APP 以后写入同一个文件即可完成配网闭环，不需要连设备的热点。 */
int tg_net_card_list(tg_net_cred_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }
    static char buf[768];
    int n = tg_storage_read_file(TG_DIR_SYSTEM "/wifi-list.json", buf, (int)sizeof(buf) - 1);
    if (n <= 0) {
        return 0;
    }
    buf[n] = 0;
    int count = 0;
    const char *p = buf;
    while (count < max) {
        const char *k = strstr(p, "\"ssid\"");
        if (k == NULL) {
            break;
        }
        k = strchr(k, ':');
        if (k == NULL) {
            break;
        }
        k++;
        while (*k == ' ' || *k == '\t') {
            k++;
        }
        if (*k != '"') {
            p = k;
            continue;
        }
        k++;
        int i = 0;
        while (*k != 0 && *k != '"' && i + 1 < (int)sizeof(out[count].ssid)) {
            out[count].ssid[i++] = *k++;
        }
        out[count].ssid[i] = 0;
        /* the password follows in the same object */
        out[count].pass[0] = 0;
        const char *q = strstr(k, "\"pass");
        const char *end = strchr(k, '}');
        if (q != NULL && (end == NULL || q < end)) {
            q = strchr(q, ':');
            if (q != NULL) {
                q++;
                while (*q == ' ' || *q == '\t') {
                    q++;
                }
                if (*q == '"') {
                    q++;
                    int j = 0;
                    while (*q != 0 && *q != '"' && j + 1 < (int)sizeof(out[count].pass)) {
                        out[count].pass[j++] = *q++;
                    }
                    out[count].pass[j] = 0;
                }
            }
        }
        if (out[count].ssid[0] != 0) {
            ESP_LOGW(TAG, "wifi-list.json: candidate %d = '%s'", count + 1, out[count].ssid);
            count++;
        }
        p = (end != NULL) ? end + 1 : k;
        if (end == NULL) {
            break;
        }
    }
    return count;
}

/* Reconnect watchdog.
 *
 * The event handler alone is not enough: it fires once per drop, a single failed esp_wifi_connect() there
 * leaves the device offline for good (and this link goes over RPC to the C5 co-processor, where a request
 * can be accepted and still not associate). The watchdog retries with a backoff, forever, and logs every
 * attempt so a silent dead link cannot hide again. */
static volatile bool s_keepalive_on;
static TaskHandle_t s_keeper_task;

static void net_keeper(void *arg)
{
    (void)arg;
    int backoff_ms = 2000;
    int attempt = 0;
    while (s_keepalive_on) {
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
        if (!s_keepalive_on) {
            break;
        }
        if (!s_want_sta || s_state != 0) {
            backoff_ms = 2000;            /* healthy: next check is quick */
            attempt = 0;
            continue;
        }
        attempt++;
        const esp_err_t err = esp_wifi_connect();
        ESP_LOGW(TAG, "link down: reconnect attempt %d -> %s", attempt, esp_err_to_name(err));
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(3000));   /* give association a chance before asking again */
        }
        if (backoff_ms < 30000) {
            backoff_ms *= 2;
        }
        if (attempt >= 8) {
            attempt = 0;
            backoff_ms = 2000;
            ESP_LOGW(TAG, "link still down after 8 tries; keeping the access point for provisioning");
        }
    }
    s_keeper_task = NULL;
    vTaskDelete(NULL);
}

void tg_net_keepalive_start(void)
{
    if (s_keepalive_on) {
        return;
    }
    s_keepalive_on = true;
    if (xTaskCreate(net_keeper, "tg_net_keep", 3072, NULL, 4, &s_keeper_task) != pdPASS) {
        s_keepalive_on = false;
        ESP_LOGW(TAG, "reconnect watchdog could not start");
    } else {
        ESP_LOGI(TAG, "reconnect watchdog started");
    }
}

static bool connect_with(const char *want_ssid, const char *want_pass)
{
    nvs_handle_t h;
    char ssid[33] = {0};
    char pass[65] = {0};

    /* An empty or erased NVS used to abort the whole function, so the card file and the compiled-in network
     * were never tried - which is exactly the state a factory reset leaves behind, and why the device sat in
     * AP mode with "no saved credentials" printed on every attempt. */
    esp_err_t e1 = ESP_ERR_NVS_NOT_FOUND;
    esp_err_t e2 = ESP_ERR_NVS_NOT_FOUND;
    if (nvs_open(TG_NET_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(ssid);
        e1 = nvs_get_str(h, "ssid", ssid, &len);
        len = sizeof(pass);
        e2 = nvs_get_str(h, "pass", pass, &len);
        nvs_close(h);
    } else {
        ESP_LOGW(TAG, "nothing stored yet, will try the card and the built-in default");
    }

    if (want_ssid != NULL && want_ssid[0] != 0) {
        snprintf(ssid, sizeof(ssid), "%s", want_ssid);
        snprintf(pass, sizeof(pass), "%s", want_pass != NULL ? want_pass : "");
        ESP_LOGI(TAG, "using the network '%s' given by the caller", ssid);
    } else if (e1 != ESP_OK || ssid[0] == 0) {
        /* nothing from the portal yet: fall back to the card, which is what
         * netcfg.py used to parse in python */
        ssid[0] = 0;
        pass[0] = 0;
        if (!creds_from_card(ssid, sizeof(ssid), pass, sizeof(pass))) {
            snprintf(ssid, sizeof(ssid), "%s", TG_NET_DEFAULT_SSID);
            snprintf(pass, sizeof(pass), "%s", TG_NET_DEFAULT_PASS);
            if (ssid[0] == 0) {
                ESP_LOGW(TAG, "no credentials anywhere, offering the setup access point");
                return false;
            }
            ESP_LOGW(TAG, "using the compiled-in network '%s'", ssid);
        }
        ESP_LOGI(TAG, "credentials from the card");
        if (ssid[0] != 0) {
            net_store(ssid, pass);          /* a card can be pulled out; remember them */
            ESP_LOGW(TAG, "card credentials stored in NVS");
        }
    }
    (void)e2;

    wifi_config_t cfg = {0};
    size_t n = strlen(ssid);
    if (n > sizeof(cfg.sta.ssid) - 1) {
        n = sizeof(cfg.sta.ssid) - 1;
    }
    memcpy(cfg.sta.ssid, ssid, n);
    n = strlen(pass);
    if (n > sizeof(cfg.sta.password) - 1) {
        n = sizeof(cfg.sta.password) - 1;
    }
    memcpy(cfg.sta.password, pass, n);

    /* keep the provisioning AP alive while the station tries to join */
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK) {
        ESP_LOGW(TAG, "wifi not initialised yet");
        return false;
    }
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    /* Disconnect before reconfiguring. With a link already up, set_config() and connect() are accepted but the
     * station keeps using the old network, and the wait for an address then times out - which reads as "join failed"
     * while the device is in fact still on the previous network. Measured exactly that when switching away from the
     * hotspot it had joined at boot. */
    {
        const esp_err_t derr = esp_wifi_disconnect();
        if (derr != ESP_OK && derr != ESP_ERR_WIFI_NOT_CONNECT) {
            ESP_LOGW(TAG, "disconnect before switch returned %d", (int)derr);
        }
        vTaskDelay(pdMS_TO_TICKS(300));      /* let the station event settle before the new configuration */
    }
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    s_want_sta = true;                 /* keep this link up from now on */
    tg_net_keepalive_start();
    static bool handlers;
    if (!handlers) {
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &net_event, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &net_event, NULL);
        handlers = true;
    }

    s_want_sta = true;
    /* power save on a hosted coprocessor makes the link look dead to the AP */
    esp_wifi_set_ps(WIFI_PS_NONE);

    /* esp_wifi_set_band_mode() returns ESP_ERR_WIFI_NOT_STARTED (12290) unless
     * WiFi is already started, so it has to come here and not after init. The
     * C5 does both bands but defaults to 2.4 GHz only. */
    {
        const esp_err_t berr = esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
        if (berr == ESP_OK) {
            ESP_LOGI(TAG, "band mode: auto (2.4/5 GHz)");
        } else {
            ESP_LOGW(TAG, "band mode auto failed (%d)", (int)berr);
        }
    }

    /* 10 dBm instead of the 20 the driver defaults to. This board's supply cannot carry the card
     * writing while the radio transmits at full power: uploads reset it with rst:0x1 (POWERON).
     * Lower power costs range and nothing else at desk distance. */
    esp_wifi_set_max_tx_power(40);
    const esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(TAG, "connect start failed (%d)", (int)err);
        return false;
    }
    s_state = 1;
    ESP_LOGI(TAG, "connecting to '%s'", ssid);

    /* A successful esp_wifi_connect() only means the request was accepted: association,
     * authentication and DHCP all happen later, and a network that is simply not there fails
     * exactly the same way as a wrong password. The device is only on the network once it
     * has an address, so that is what decides success - the caller can then move on to the
     * next candidate network instead of believing the first one worked. */
    for (int i = 0; i < 100 && s_state != 2; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_state == 2) {
        ESP_LOGI(TAG, "joined '%s' with an address", ssid);
        return true;
    }
    s_want_sta = false;
    ESP_LOGW(TAG, "'%s' did not give an address", ssid);
    return false;
}

/* Public entry points: without an explicit network the stored credentials decide (NVS,
 * then the card, then the compiled default); with one, the caller knows better. */
bool tg_net_connect(void)
{
    return connect_with(NULL, NULL);
}

bool tg_net_connect_ssid(const char *want_ssid, const char *want_pass)
{
    return connect_with(want_ssid, want_pass);
}

/* 0 = idle/failed, 1 = joined, 2 = has an IP (cached, never polls the RPC) */
int tg_net_status(void)
{
    return s_state;
}

static mp_obj_t py_net_channel(void)
{
    return mp_obj_new_int(tg_net_channel());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_net_channel_obj, py_net_channel);

static mp_obj_t py_set_band(mp_obj_t mode)
{
    return mp_obj_new_bool(tg_net_set_band((int)mp_obj_get_int(mode)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_set_band_obj, py_set_band);

static mp_obj_t py_set_country(mp_obj_t cc)
{
    return mp_obj_new_bool(tg_net_set_country(mp_obj_str_get_str(cc)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_set_country_obj, py_set_country);

static mp_obj_t py_get_band(void)
{
    return mp_obj_new_int(tg_net_get_band());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_get_band_obj, py_get_band);

static mp_obj_t py_ap_up(void)
{
    return mp_obj_new_bool(tg_net_ap_up());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_ap_up_obj, py_ap_up);

static mp_obj_t py_connect(void)
{
    return mp_obj_new_bool(tg_net_connect());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_connect_obj, py_connect);
/* tg_net.connect_ssid(ssid, pass) - join a network with credentials handed in at runtime.
 *
 * This is what provisioning needs: the credentials arrive from the phone, not from the saved configuration, so the
 * argument-less connect() is not enough. Returns True when the station is up and has an address.
 */
static mp_obj_t py_connect_ssid(mp_obj_t ssid_in, mp_obj_t pass_in)
{
    const char *ssid = mp_obj_str_get_str(ssid_in);
    const char *pass = mp_obj_str_get_str(pass_in);
    return mp_obj_new_bool(tg_net_connect_ssid(ssid, pass));
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_connect_ssid_obj, py_connect_ssid);


static mp_obj_t py_status(void)
{
    return mp_obj_new_int(tg_net_status());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_status_obj, py_status);

static const mp_rom_map_elem_t tg_net_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_net) },
    { MP_ROM_QSTR(MP_QSTR_ap_up), MP_ROM_PTR(&py_ap_up_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_band), MP_ROM_PTR(&py_set_band_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_band), MP_ROM_PTR(&py_get_band_obj) },
  { MP_ROM_QSTR(MP_QSTR_channel), MP_ROM_PTR(&py_net_channel_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_country), MP_ROM_PTR(&py_set_country_obj) },
    { MP_ROM_QSTR(MP_QSTR_connect), MP_ROM_PTR(&py_connect_obj) },
    { MP_ROM_QSTR(MP_QSTR_connect_ssid), MP_ROM_PTR(&py_connect_ssid_obj) },
    { MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&py_status_obj) },
};
static MP_DEFINE_CONST_DICT(tg_net_globals, tg_net_globals_table);

const mp_obj_module_t tg_net_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&tg_net_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_net, tg_net_module);

/* True when a network is stored either in NVS or on the card. The shell asks this at boot: with nothing stored the
 * unit has never been set up, so the walkthrough (which carries the provisioning step) is the right first screen. */
bool tg_net_have_credentials(void)
{
    char ssid[33] = { 0 };
    nvs_handle_t h;
    if (nvs_open(TG_NET_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(ssid);
        const esp_err_t e = nvs_get_str(h, "ssid", ssid, &len);
        nvs_close(h);
        if (e == ESP_OK && ssid[0] != 0) {
            return true;
        }
    }
    tg_net_cred_t one[1];
    return tg_net_card_list(one, 1) > 0;
}

