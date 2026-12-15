/*
 * tg_c5ota - update the ESP32-C5 co-processor firmware over SDIO.
 *
 * Part of TGOS (MicroPython usermod).
 *
 * The P4 talks to the C5 through esp_hosted, which also implements a
 * "host performs slave OTA" protocol. The C5 has two OTA slots, and the image
 * is written into the *inactive* one, so a failed transfer never touches the
 * firmware that is currently running. Only activate() switches the boot slot,
 * and that is what makes this safe:
 *
 *     begin() -> write()... -> end()   (image verified by the C5)
 *     activate()                        (optional, reboots the C5)
 *
 * If anything goes wrong before activate(), the C5 keeps running the old
 * firmware untouched.
 */

#include <stdio.h>
#include <string.h>

#include "py/runtime.h"
#include "py/obj.h"
#include "py/builtin.h"
#include "py/mphal.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_image_format.h"
#include "esp_app_format.h"

#include "esp_hosted.h"
#include "esp_hosted_ota.h"

static const char *TAG = "tg_c5ota";

/* One SDIO transfer is ~1400 bytes in the esp_hosted examples */
#define CHUNK_SIZE 1400

static bool s_open;

/* --------------------------------------------------------------- helpers */

/* MicroPython keeps its filesystems in its own VFS layer, so plain fopen()
 * cannot see paths like /sd/... . Go through the builtin open() instead. */
static mp_obj_t vfs_open_rb(mp_obj_t path)
{
    mp_obj_t args[2] = {path, MP_OBJ_NEW_QSTR(MP_QSTR_rb)};
    return mp_builtin_open(2, args, (mp_map_t *)&mp_const_empty_map);
}

static mp_obj_t vfs_read(mp_obj_t f, size_t n)
{
    return mp_call_function_1(mp_load_attr(f, MP_QSTR_read), mp_obj_new_int((mp_int_t)n));
}

static void vfs_close(mp_obj_t f)
{
    mp_call_function_0(mp_load_attr(f, MP_QSTR_close));
}

/* Validate what we can from the leading bytes: the image must carry the ESP
 * app magic and a plausible segment count. The full length is checked while
 * streaming, and the C5 itself verifies the checksum/hash before switching. */
static void check_image_header(const char *path, const uint8_t *buf, size_t len)
{
    if (len < sizeof(esp_image_header_t)) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s: file too short"), path);
    }
    esp_image_header_t hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.magic != ESP_IMAGE_HEADER_MAGIC) {
        mp_raise_msg_varg(&mp_type_ValueError,
                          MP_ERROR_TEXT("%s: not an ESP image (magic 0x%02x)"), path, hdr.magic);
    }
    if (hdr.segment_count == 0 || hdr.segment_count > 16) {
        mp_raise_msg_varg(&mp_type_ValueError,
                          MP_ERROR_TEXT("%s: bad segment count %d"), path, hdr.segment_count);
    }
    ESP_LOGI(TAG, "%s: image header ok, %u segments, hash=%d",
             path, hdr.segment_count, hdr.hash_appended);
}

/* ------------------------------------------------------------ public API */

static mp_obj_t py_info(void)
{
    esp_hosted_coprocessor_fwver_t ver;
    memset(&ver, 0, sizeof(ver));
    int rc = esp_hosted_get_coprocessor_fwversion(&ver);
    mp_obj_t dict = mp_obj_new_dict(5);
    if (rc == 0) {
        mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_slave_major), mp_obj_new_int(ver.major1));
        mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_slave_minor), mp_obj_new_int(ver.minor1));
        mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_slave_patch), mp_obj_new_int(ver.patch1));
    }
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_version_ok), mp_obj_new_bool(rc == 0));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_open), mp_obj_new_bool(s_open));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_info_obj, py_info);

static mp_obj_t py_begin(void)
{
    if (s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: already open"));
    }
    esp_err_t err = esp_hosted_slave_ota_begin();
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: begin failed (%d)"), (int)err);
    }
    s_open = true;
    ESP_LOGI(TAG, "slave OTA session started");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_begin_obj, py_begin);

static mp_obj_t py_write(mp_obj_t data)
{
    if (!s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: not open"));
    }
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data, &buf, MP_BUFFER_READ);
    esp_err_t err = esp_hosted_slave_ota_write((uint8_t *)buf.buf, (uint32_t)buf.len);
    if (err != ESP_OK) {
        esp_hosted_slave_ota_end();
        s_open = false;
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: write failed (%d)"), (int)err);
    }
    return mp_obj_new_int((mp_int_t)buf.len);
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_write_obj, py_write);

static mp_obj_t py_end(void)
{
    if (!s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: not open"));
    }
    esp_err_t err = esp_hosted_slave_ota_end();
    s_open = false;
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError,
                          MP_ERROR_TEXT("tg_c5ota: image rejected by the co-processor (%d)"), (int)err);
    }
    ESP_LOGI(TAG, "slave OTA image accepted (still running the old firmware)");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_end_obj, py_end);

static mp_obj_t py_activate(void)
{
    esp_err_t err = esp_hosted_slave_ota_activate();
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: activate failed (%d)"), (int)err);
    }
    ESP_LOGI(TAG, "slave OTA activated, co-processor is rebooting into the new image");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_activate_obj, py_activate);

/* update_from_file(path, activate=True) -> bytes written
 *
 * Streams an ESP app image from the TF card (or any vfs path) into the C5.
 * With activate=False the image is only stored; a later tg_c5ota.activate()
 * switches to it.
 */
static mp_obj_t py_update_from_file(size_t n_args, const mp_obj_t *args)
{
    const char *path = mp_obj_str_get_str(args[0]);
    const bool do_activate = (n_args >= 2) ? mp_obj_is_true(args[1]) : true;

    if (s_open) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: session already open"));
    }

    mp_obj_t f = vfs_open_rb(args[0]);
    if (f == MP_OBJ_NULL) {
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("tg_c5ota: cannot open %s"), path);
    }

    /* first chunk: validate the image header and remember it for streaming */
    mp_obj_t first = vfs_read(f, CHUNK_SIZE);
    mp_buffer_info_t first_buf;
    mp_get_buffer_raise(first, &first_buf, MP_BUFFER_READ);
    check_image_header(path, (const uint8_t *)first_buf.buf, first_buf.len);

    esp_err_t err = esp_hosted_slave_ota_begin();
    if (err != ESP_OK) {
        vfs_close(f);
        mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("tg_c5ota: begin failed (%d)"), (int)err);
    }
    s_open = true;

    /* The C5 OTA slots are 0x1E0000 bytes each; enforce that while streaming
     * so an oversized file is rejected instead of overrunning the slot. */
    const size_t slot_limit = 0x1E0000;
    size_t sent = 0;
    while (true) {
        mp_obj_t chunk = (sent == 0) ? first : vfs_read(f, CHUNK_SIZE);
        mp_buffer_info_t buf;
        mp_get_buffer_raise(chunk, &buf, MP_BUFFER_READ);
        if (buf.len == 0) {
            break;
        }
        if (sent + buf.len > slot_limit) {
            vfs_close(f);
            esp_hosted_slave_ota_end();
            s_open = false;
            mp_raise_msg_varg(&mp_type_ValueError,
                              MP_ERROR_TEXT("%s: image exceeds the %u byte slot"),
                              path, (unsigned)slot_limit);
        }
        err = esp_hosted_slave_ota_write((uint8_t *)buf.buf, (uint32_t)buf.len);
        if (err != ESP_OK) {
            vfs_close(f);
            esp_hosted_slave_ota_end();
            s_open = false;
            mp_raise_msg_varg(&mp_type_RuntimeError,
                              MP_ERROR_TEXT("tg_c5ota: write failed (%d) at %u bytes"),
                              (int)err, (unsigned)sent);
        }
        sent += buf.len;
        if (buf.len < CHUNK_SIZE) {
            break; /* short read == end of file */
        }
    }
    vfs_close(f);

    err = esp_hosted_slave_ota_end();
    s_open = false;
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_RuntimeError,
                          MP_ERROR_TEXT("tg_c5ota: image rejected by the co-processor (%d)"), (int)err);
    }
    ESP_LOGI(TAG, "pushed %u bytes to the C5", (unsigned)sent);

    if (do_activate) {
        err = esp_hosted_slave_ota_activate();
        if (err != ESP_OK) {
            mp_raise_msg_varg(&mp_type_RuntimeError,
                              MP_ERROR_TEXT("tg_c5ota: activate failed (%d)"), (int)err);
        }
        ESP_LOGI(TAG, "activated; the C5 is rebooting");
    }
    return mp_obj_new_int((mp_int_t)sent);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_update_from_file_obj, 1, 2, py_update_from_file);

static const mp_rom_map_elem_t tg_c5ota_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_c5ota)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&py_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&py_write_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&py_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_activate), MP_ROM_PTR(&py_activate_obj)},
    {MP_ROM_QSTR(MP_QSTR_update_from_file), MP_ROM_PTR(&py_update_from_file_obj)},
};
static MP_DEFINE_CONST_DICT(tg_c5ota_globals, tg_c5ota_globals_table);

const mp_obj_module_t tg_c5ota_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&tg_c5ota_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_c5ota, tg_c5ota_module);
