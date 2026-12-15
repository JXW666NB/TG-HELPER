/*
 * tg_bt - bring up the co-processor Bluetooth controller.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * With esp_hosted the BT controller lives on the co-processor (ESP32-C5) while
 * the NimBLE host stack runs on the P4. Before the host stack can talk HCI, the
 * remote controller has to be initialised and enabled through the hosted RPC:
 *
 *     esp_hosted_bt_controller_init()
 *     esp_hosted_bt_controller_enable()
 *
 * MicroPython's bluetooth module never does that (the esp_hosted examples call
 * it from main.c), so bluetooth.BLE().active(True) fails with ETIMEDOUT.
 * Calling tg_bt.init() first fixes it.
 */

#include <string.h>

#include "py/runtime.h"
#include "py/obj.h"

#include "esp_err.h"
#include "esp_log.h"

#include "esp_hosted.h"
#include "esp_hosted_misc.h"

static const char *TAG = "tg_bt";

static bool s_inited;
static bool s_enabled;

static mp_obj_t py_init(void)
{
    if (s_inited && s_enabled) {
        return mp_const_true;
    }
    if (!s_inited) {
        esp_err_t err = esp_hosted_bt_controller_init();
        if (err != ESP_OK) {
            mp_raise_msg_varg(&mp_type_RuntimeError,
                              MP_ERROR_TEXT("tg_bt: controller init failed (%d)"), (int)err);
        }
        s_inited = true;
        ESP_LOGI(TAG, "co-processor BT controller initialised");
    }
    if (!s_enabled) {
        esp_err_t err = esp_hosted_bt_controller_enable();
        if (err != ESP_OK) {
            mp_raise_msg_varg(&mp_type_RuntimeError,
                              MP_ERROR_TEXT("tg_bt: controller enable failed (%d)"), (int)err);
        }
        s_enabled = true;
        ESP_LOGI(TAG, "co-processor BT controller enabled");
    }
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_init_obj, py_init);

static mp_obj_t py_deinit(void)
{
    if (s_enabled) {
        esp_hosted_bt_controller_disable();
        s_enabled = false;
    }
    if (s_inited) {
        esp_hosted_bt_controller_deinit(false);
        s_inited = false;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_deinit_obj, py_deinit);

static mp_obj_t py_status(void)
{
    mp_obj_t dict = mp_obj_new_dict(3);
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_inited), mp_obj_new_bool(s_inited));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_enabled), mp_obj_new_bool(s_enabled));
    /* address of the controller as seen by the host stack (may be empty) */
    const uint8_t *mac = NULL;
    (void)mac;
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_bt_ready), mp_obj_new_bool(s_enabled));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_status_obj, py_status);

static const mp_rom_map_elem_t tg_bt_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_bt)},
    {MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&py_init_obj)},
    {MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&py_deinit_obj)},
    {MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&py_status_obj)},
};
static MP_DEFINE_CONST_DICT(tg_bt_globals, tg_bt_globals_table);

const mp_obj_module_t tg_bt_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&tg_bt_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_bt, tg_bt_module);
