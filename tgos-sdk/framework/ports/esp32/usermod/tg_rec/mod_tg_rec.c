/*
 * Python bindings for the guided IMU recorder.
 *
 *   tg_rec.start()   -> True when a session was started
 *   tg_rec.stop()
 *   tg_rec.active()
 *   tg_rec.status()  -> (step, steps, samples, marks)
 */

#include "py/runtime.h"

#include "tg_input.h"
#include "tg_rec.h"

static mp_obj_t py_start(void)
{
    /* the recorder shares the I2C bus the input layer already opened */
    tg_rec_bind_bus(tg_input_bus());
    return mp_obj_new_bool(tg_rec_start());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_start_obj, py_start);

static mp_obj_t py_stop(void)
{
    tg_rec_stop();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_stop_obj, py_stop);

static mp_obj_t py_active(void)
{
    return mp_obj_new_bool(tg_rec_active());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_active_obj, py_active);

static mp_obj_t py_status(void)
{
    int step = 0, steps = 0, samples = 0, marks = 0;
    tg_rec_status(&step, &steps, &samples, &marks);
    mp_obj_t t[4] = {
        mp_obj_new_int(step),
        mp_obj_new_int(steps),
        mp_obj_new_int(samples),
        mp_obj_new_int(marks),
    };
    return mp_obj_new_tuple(4, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_status_obj, py_status);

static const mp_rom_map_elem_t mod_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_rec)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&py_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&py_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_active), MP_ROM_PTR(&py_active_obj)},
    {MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&py_status_obj)},
};
static MP_DEFINE_CONST_DICT(mod_globals, mod_globals_table);

const mp_obj_module_t mp_module_tg_rec = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&mod_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_rec, mp_module_tg_rec);
