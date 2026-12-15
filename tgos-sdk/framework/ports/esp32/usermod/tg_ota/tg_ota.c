/*
 * tg_ota - firmware update for TGOS.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * The partition table has two 8 MiB OTA slots (ota_0 / ota_1) plus otadata,
 * so a new firmware can be written to the inactive slot while the current one
 * keeps running. After a successful write the boot partition is switched and
 * the device restarts into the new image.
 *
 * Two entry points:
 *   streaming  - begin()/write()/end(), used by the HTTP upload path
 *   from file  - update_from_file(path), used for "copy a .bin onto the vfs
 *                or the SD card and let the device update itself"
 *
 * esp_ota_* validates the image header and checksum, so a truncated or bogus
 * file is rejected instead of bricking the device.
 */

#include <stdio.h>
#include <string.h>

#include "py/runtime.h"
#include "py/obj.h"
#include "py/builtin.h"
#include "py/mphal.h"
#include "py/stream.h"

#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_log.h"

static const char *TAG = "tg_ota";

static esp_ota_handle_t s_handle;
static const esp_partition_t *s_target;
static bool s_open;

static void ota_reset_state(void)
{
    s_open = false;
    s_target = NULL;
    s_handle = 0;
}

/* Remaining payload that may still be written (0 when not open) */
static mp_obj_t py_begin(void)
{
    if (s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: already open"));
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next == NULL) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: no update partition"));
    }
    if (running != NULL && next->address == running->address) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: next slot is the running one"));
    }
    esp_err_t err = esp_ota_begin(next, OTA_SIZE_UNKNOWN, &s_handle);
    if (err != ESP_OK) {
        ota_reset_state();
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: begin failed (%d)"), (int)err);
    }
    s_target = next;
    s_open = true;
    ESP_LOGI(TAG, "update started -> %s @0x%lx", next->label, (unsigned long)next->address);
    return mp_obj_new_int((mp_int_t)next->size);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_begin_obj, py_begin);

static mp_obj_t py_write(mp_obj_t data)
{
    if (!s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: not open"));
    }
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data, &buf, MP_BUFFER_READ);
    esp_err_t err = esp_ota_write(s_handle, buf.buf, buf.len);
    if (err != ESP_OK) {
        esp_ota_abort(s_handle);
        ota_reset_state();
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: write failed (%d)"), (int)err);
    }
    return mp_obj_new_int((mp_int_t)buf.len);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_write_obj, py_write);

/* Finish, verify, switch boot partition. Returns the new slot label. */
static mp_obj_t py_end(void)
{
    if (!s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: not open"));
    }
    esp_err_t err = esp_ota_end(s_handle);
    s_open = false;
    if (err != ESP_OK) {
        ota_reset_state();
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: image invalid (%d)"), (int)err);
    }
    err = esp_ota_set_boot_partition(s_target);
    const char *label = s_target->label;
    ota_reset_state();
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: set boot failed (%d)"), (int)err);
    }
    ESP_LOGI(TAG, "update complete, will boot from %s", label);
    return mp_obj_new_str(label, strlen(label));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_end_obj, py_end);

static mp_obj_t py_abort(void)
{
    if (s_open) {
        esp_ota_abort(s_handle);
        ota_reset_state();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_abort_obj, py_abort);

static mp_obj_t py_running(void)
{
    const esp_partition_t *p = esp_ota_get_running_partition();
    const char *label = p ? p->label : "?";
    return mp_obj_new_str(label, strlen(label));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_running_obj, py_running);

static mp_obj_t py_next(void)
{
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    const char *label = p ? p->label : "none";
    return mp_obj_new_str(label, strlen(label));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_next_obj, py_next);

/* Restart into the (newly selected) firmware */
static mp_obj_t py_reboot(void)
{
    /* give the caller a moment to flush its own output */
    mp_hal_delay_ms(50);
    esp_restart();
    return mp_const_none; /* not reached */
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_reboot_obj, py_reboot);

/* update_from_file(path) -> slot label
 *
 * Streams a .bin from any VFS path (internal filesystem or SD card) into the
 * inactive OTA slot. Typical use: copy update.bin to the card, call this, then
 * reboot into the new firmware.
 */
static mp_obj_t py_update_from_file(mp_obj_t path_in)
{
    const char *path = mp_obj_str_get_str(path_in);
    if (s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: already open"));
    }

    /* MicroPython keeps /sd and the internal FS in its own VFS layer, so
     * fopen() cannot see them; use the builtin open() instead. */
    mp_obj_t open_args[2] = {path_in, MP_OBJ_NEW_QSTR(MP_QSTR_rb)};
    mp_obj_t f = mp_builtin_open(2, open_args, (mp_map_t *)&mp_const_empty_map);
    if (f == MP_OBJ_NULL) {
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("tg_ota: cannot open %s"), path);
    }
    mp_obj_t read_fn = mp_load_attr(f, MP_QSTR_read);
    mp_obj_t close_fn = mp_load_attr(f, MP_QSTR_close);

    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next == NULL) {
        mp_call_function_0(close_fn);
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: no update partition"));
    }

    esp_err_t err = esp_ota_begin(next, OTA_SIZE_UNKNOWN, &s_handle);
    if (err != ESP_OK) {
        mp_call_function_0(close_fn);
        ota_reset_state();
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: begin failed (%d)"), (int)err);
    }
    s_target = next;
    s_open = true;

    size_t total = 0;
    while (true) {
        mp_obj_t chunk = mp_call_function_1(read_fn, mp_obj_new_int(4096));
        mp_buffer_info_t buf;
        mp_get_buffer_raise(chunk, &buf, MP_BUFFER_READ);
        if (buf.len == 0) {
            break;
        }
        err = esp_ota_write(s_handle, buf.buf, buf.len);
        if (err != ESP_OK) {
            mp_call_function_0(close_fn);
            esp_ota_abort(s_handle);
            ota_reset_state();
            mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: write failed (%d) at %u"),
                              (int)err, (unsigned)total);
        }
        total += buf.len;
    }
    mp_call_function_0(close_fn);

    err = esp_ota_end(s_handle);
    s_open = false;
    if (err != ESP_OK) {
        ota_reset_state();
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: image invalid (%d)"), (int)err);
    }
    err = esp_ota_set_boot_partition(s_target);
    const char *label = s_target->label;
    ota_reset_state();
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_ota: set boot failed (%d)"), (int)err);
    }
    ESP_LOGI(TAG, "flashed %u bytes from %s -> %s", (unsigned)total, path, label);
    return mp_obj_new_str(label, strlen(label));
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_update_from_file_obj, py_update_from_file);

static mp_obj_t py_info(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    mp_obj_t dict = mp_obj_new_dict(6);
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_running),
                      mp_obj_new_str(running ? running->label : "?", running ? strlen(running->label) : 1));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_next),
                      mp_obj_new_str(next ? next->label : "none", next ? strlen(next->label) : 4));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_slot_size),
                      mp_obj_new_int(next ? (mp_int_t)next->size : 0));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_open), mp_obj_new_bool(s_open));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_info_obj, py_info);

static const mp_rom_map_elem_t tg_ota_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_ota)},
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&py_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&py_write_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&py_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_abort), MP_ROM_PTR(&py_abort_obj)},
    {MP_ROM_QSTR(MP_QSTR_running), MP_ROM_PTR(&py_running_obj)},
    {MP_ROM_QSTR(MP_QSTR_next), MP_ROM_PTR(&py_next_obj)},
    {MP_ROM_QSTR(MP_QSTR_reboot), MP_ROM_PTR(&py_reboot_obj)},
    {MP_ROM_QSTR(MP_QSTR_update_from_file), MP_ROM_PTR(&py_update_from_file_obj)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_info_obj)},
};
static MP_DEFINE_CONST_DICT(tg_ota_globals, tg_ota_globals_table);

const mp_obj_module_t tg_ota_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&tg_ota_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_ota, tg_ota_module);
