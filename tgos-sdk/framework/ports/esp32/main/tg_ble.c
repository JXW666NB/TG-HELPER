/* tg_ble - the BLE link, owned by the system rather than by an application.
 *
 * Measured reason for this file's existence: advertising belongs to whoever started it, so an application that
 * advertises stops doing so the moment it exits. Provisioning, notification forwarding and anti-lost have to be
 * there from boot, hence a system service.
 *
 * Consequence, checked before writing: MicroPython initialises NimBLE lazily, inside mp_bluetooth_init()
 * (modbluetooth_nimble.c calls nimble_port_init() there). This file takes that role over at boot, so an application
 * can no longer bring up its own BLE; it will have to ask this service.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_hosted_misc.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "tg_ble";

#define TG_BLE_SVC     0xFFE0
#define TG_BLE_CHR_RX  0xFFE1        /* phone -> glasses, write */
#define TG_BLE_CHR_TX  0xFFE2        /* glasses -> phone, notify */

static uint8_t s_own_addr_type;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_val_handle;
static volatile uint32_t s_rx_count;
static volatile uint32_t s_rx_bytes;
static volatile bool s_running;
static char s_last_rx[64];

static int gatt_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(TG_BLE_SVC),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(TG_BLE_CHR_RX),
                .access_cb = gatt_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(TG_BLE_CHR_TX),
                .access_cb = gatt_access,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_tx_val_handle,
            },
            { 0 },
        },
    },
    { 0 },
};

/* One place where a written command arrives. The protocol on top is still being decided, so this only records what
 * came in - enough to prove the path with a phone or a PC script, and nothing to rewrite when the protocol lands. */
static int gatt_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return 0;
    }
    const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    const uint16_t copy = (len < sizeof(s_last_rx) - 1) ? len : (uint16_t)(sizeof(s_last_rx) - 1);
    if (ble_hs_mbuf_to_flat(ctxt->om, s_last_rx, copy, NULL) == 0) {
        s_last_rx[copy] = 0;
    }
    s_rx_count++;
    s_rx_bytes += len;
    ESP_LOGI(TAG, "rx %u bytes: %s", (unsigned)len, s_last_rx);
    return 0;
}

static void advertise(void)
{
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = (ble_uuid16_t[]) { BLE_UUID16_INIT(TG_BLE_SVC) };
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv fields: %d", rc);
    }

    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    const char *name = ble_svc_gap_device_name();
    rsp.name = (uint8_t *)name;
    rsp.name_len = (uint8_t)strlen(name);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGW(TAG, "scan rsp: %d", rc);
    }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, NULL, NULL);
    if (rc == 0) {
        s_running = true;
        ESP_LOGI(TAG, "advertising as \"%s\"", name);
    } else {
        ESP_LOGW(TAG, "adv start: %d", rc);
    }
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) == 0) {
        ble_hs_id_infer_auto(0, &s_own_addr_type);
        advertise();
    }
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset, reason %d", reason);
    s_running = false;
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* Bring the controller up, waiting for the co-processor link if it is not ready yet.
 *
 * This service is started from the C boot path, before the SDIO link to the C5 has finished coming up, and the
 * controller calls fail there - which showed up later as HCI timeouts and a host that reset in a loop. Waiting for
 * the link instead of ignoring the error is what makes the difference between "advertises" and "connectable".
 */
static bool controller_up_with_wait(int tries, int delay_ms)
{
    for (int i = 0; i < tries; i++) {
        const esp_err_t a = esp_hosted_bt_controller_init();
        const esp_err_t b = esp_hosted_bt_controller_enable();
        if (a == ESP_OK && b == ESP_OK) {
            ESP_LOGI(TAG, "controller ready after %d attempt(s)", i + 1);
            return true;
        }
        if (i == 0) {
            ESP_LOGI(TAG, "controller not ready yet (%d/%d), waiting", (int)a, (int)b);
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
    ESP_LOGE(TAG, "controller never became ready");
    return false;
}

bool tg_ble_start(void)
{
    if (s_running) {
        return true;
    }
    /* Wait for the co-processor link to settle before touching the host.
     *
     * The controller calls return -1 here even when the controller is in fact already up (the hosted stack brings it
     * up itself), so an error is treated as "probably already initialised" rather than as a failure - the first
     * version returned early and never started the host at all. What genuinely fails is starting the host too early:
     * that produced HCI timeouts and a reset loop, hence the delay. */
    vTaskDelay(pdMS_TO_TICKS(6000));
    controller_up_with_wait(3, 500);

    if (nimble_port_init() != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed");
        return false;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set("TGOS-P4");
    ble_gatts_count_cfg(s_services);
    const int rc = ble_gatts_add_svcs(s_services);
    if (rc != 0) {
        ESP_LOGE(TAG, "add services: %d", rc);
        return false;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    nimble_port_freertos_init(host_task);
    ESP_LOGI(TAG, "host started");
    return true;
}

bool tg_ble_running(void)
{
    return s_running;
}

void tg_ble_stats(uint32_t *rx_count, uint32_t *rx_bytes, const char **last)
{
    if (rx_count) {
        *rx_count = s_rx_count;
    }
    if (rx_bytes) {
        *rx_bytes = s_rx_bytes;
    }
    if (last) {
        *last = s_last_rx;
    }
}
