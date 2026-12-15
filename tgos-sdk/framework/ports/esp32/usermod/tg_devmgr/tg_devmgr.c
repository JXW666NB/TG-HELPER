/*
 * tg_devmgr - see tg_devmgr.h for why this exists.
 *
 * Kept deliberately small: a table, a mutex, reference counts and a priority rule. No allocation after
 * boot, no callbacks into Python, no dynamic discovery. The point is not to be Windows; it is that
 * every resource has one owner and the owner is written down somewhere.
 */
#include "tg_devmgr.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "tg_dev";

typedef struct {
    tg_dev_desc_t desc;
    char owner[TG_DEV_OWNER_MAX];
    int refs;
    bool up;
} dev_slot_t;

static dev_slot_t s_devs[TG_DEV_MAX];
static int s_count;
static SemaphoreHandle_t s_lock;

static void lock_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}

static dev_slot_t *find(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_devs[i].desc.name, name) == 0) {
            return &s_devs[i];
        }
    }
    return NULL;
}

void tg_dev_register(const tg_dev_desc_t *desc)
{
    if (desc == NULL || desc->name == NULL) {
        return;
    }
    lock_init();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    dev_slot_t *slot = find(desc->name);
    if (slot == NULL) {
        if (s_count >= TG_DEV_MAX) {
            ESP_LOGE(TAG, "registry full, %s not registered", desc->name);
            xSemaphoreGive(s_lock);
            return;
        }
        slot = &s_devs[s_count++];
        memset(slot, 0, sizeof(*slot));
    }
    slot->desc = *desc;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "registered %s (priority %d%s)", desc->name, desc->priority,
             desc->always_on ? ", always on" : "");
}

static int do_acquire(const char *name, const char *owner, const void *arg, int caller_prio);

int tg_dev_acquire(const char *name, const char *owner, const void *arg)
{
    return do_acquire(name, owner, arg, -1000);      /* -1000: use the device's own priority */
}

int tg_dev_acquire_prio(const char *name, const char *owner, const void *arg, int prio)
{
    return do_acquire(name, owner, arg, prio);
}

static int do_acquire(const char *name, const char *owner, const void *arg, int caller_prio)
{
    lock_init();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    dev_slot_t *d = find(name);
    if (d == NULL) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "acquire %s by %s: no such device", name, owner ? owner : "?");
        return -1;
    }
    if (owner == NULL) {
        owner = "?";
    }
    if (d->refs > 0 && strcmp(d->owner, owner) != 0) {
        /* Someone else has it. Preempt only if we outrank them; the displaced holder is told, so it
         * can stand down in its own time instead of being raced. */
        const int my_prio = (caller_prio > -1000) ? caller_prio
                                                  : ((d->desc.priority >= 0) ? d->desc.priority : 0);
        if (my_prio <= d->desc.priority) {
            ESP_LOGW(TAG, "%s is held by %s; %s cannot take it", name, d->owner, owner);
            xSemaphoreGive(s_lock);
            return -1;
        }
        ESP_LOGW(TAG, "%s preempted: %s -> %s", name, d->owner, owner);
        /* The OS-level hand-over is the driver's business: its up() is called again below and is
         * required to be idempotent while the hardware is already running. */
        d->refs = 0;
    }
    if (d->refs == 0) {
        snprintf(d->owner, sizeof(d->owner), "%s", owner);
        if (!d->up && d->desc.ops.up != NULL) {
            /* Bring it up with the registry unlocked: a driver may take milliseconds, and holding
             * the table while it does would block every other device query. */
            const int rc = d->desc.ops.up(arg);
            if (rc != 0) {
                ESP_LOGE(TAG, "%s failed to come up for %s", name, owner);
                d->owner[0] = 0;
                xSemaphoreGive(s_lock);
                return -1;
            }
            d->up = true;
        }
    }
    d->refs++;
    const int refs = d->refs;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "%s held by %s (refs %d)", name, owner, refs);
    return 0;
}

void tg_dev_release(const char *name, const char *owner)
{
    lock_init();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    dev_slot_t *d = find(name);
    if (d == NULL || d->refs == 0) {
        xSemaphoreGive(s_lock);
        return;
    }
    if (owner != NULL && strcmp(d->owner, owner) != 0) {
        ESP_LOGW(TAG, "%s release by %s ignored, held by %s", name, owner, d->owner);
        xSemaphoreGive(s_lock);
        return;
    }
    d->refs--;
    if (d->refs > 0) {
        xSemaphoreGive(s_lock);
        return;
    }
    d->owner[0] = 0;
    const bool shut = !d->desc.always_on && d->up;
    d->up = false;
    xSemaphoreGive(s_lock);
    if (shut && d->desc.ops.down != NULL) {
        d->desc.ops.down();
    }
    ESP_LOGI(TAG, "%s released", name);
}

bool tg_dev_held_by(const char *name, const char *owner)
{
    lock_init();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    dev_slot_t *d = find(name);
    bool held = false;
    if (d != NULL && d->refs > 0) {
        held = (owner == NULL) || (strcmp(d->owner, owner) == 0);
    }
    xSemaphoreGive(s_lock);
    return held;
}

void tg_dev_dump(void)
{
    lock_init();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ESP_LOGI(TAG, "%d device(s):", s_count);
    for (int i = 0; i < s_count; i++) {
        ESP_LOGI(TAG, "  %-8s refs=%d up=%d holder=%s", s_devs[i].desc.name, s_devs[i].refs,
                 (int)s_devs[i].up, s_devs[i].refs ? s_devs[i].owner : "-");
    }
    xSemaphoreGive(s_lock);
}

int tg_dev_snapshot(char names[][TG_DEV_NAME_MAX], char owners[][TG_DEV_OWNER_MAX], int *refs,
                    int *ups, int max)
{
    lock_init();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = 0;
    for (int i = 0; i < s_count && n < max; i++, n++) {
        snprintf(names[n], TG_DEV_NAME_MAX, "%s", s_devs[i].desc.name);
        snprintf(owners[n], TG_DEV_OWNER_MAX, "%s", s_devs[i].refs ? s_devs[i].owner : "-");
        refs[n] = s_devs[i].refs;
        ups[n] = s_devs[i].up ? 1 : 0;
    }
    xSemaphoreGive(s_lock);
    return n;
}

/* How many devices the registry knows: a one-line answer to "is the manager actually in use". */
int tg_dev_count(void)
{
    return s_count;
}

/* ------------------------------------------------------------------ python

 * Applications need the same claim the C side uses: "I want the microphone, 16 kHz, for a moment".
 * Without it a recording app has no way to ask and no way to stand down, which is exactly the situation
 * the design rules forbid.
 */
#include "py/runtime.h"
#include "py/objstr.h"

static mp_obj_t py_dev_acquire(size_t n_args, const mp_obj_t *args)
{
    const char *name = mp_obj_str_get_str(args[0]);
    const char *owner = mp_obj_str_get_str(args[1]);
    int rate = (n_args >= 3) ? mp_obj_get_int(args[2]) : 16000;
    /* Applications claim at TG_DEV_PRIO_RECORDER, not at the device's own priority.
     *
     * With the microphone now genuinely leased (the capture hub holds it at TG_DEV_PRIO_WAKE for as long as it
     * runs), a claim at the device priority would be refused for ever and no application could ever record. The
     * recorder priority outranks the hub, so an application can take the microphone from the wake engine, while an
     * assistant turn - TG_DEV_PRIO_ASSISTANT - still outranks the application and is never interrupted by it. */
    extern int tg_dev_acquire_prio(const char *name, const char *owner, const void *arg, int prio);
    return mp_obj_new_int(tg_dev_acquire_prio(name, owner,
                                              (rate > 0) ? (const void *)&rate : NULL,
                                              TG_DEV_PRIO_RECORDER));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_dev_acquire_obj, 2, 3, py_dev_acquire);

static mp_obj_t py_dev_release(mp_obj_t name_in, mp_obj_t owner_in)
{
    tg_dev_release(mp_obj_str_get_str(name_in), mp_obj_str_get_str(owner_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_dev_release_obj, py_dev_release);

static mp_obj_t py_dev_held_by(mp_obj_t name_in, mp_obj_t owner_in)
{
    const char *owner = mp_obj_is_str(owner_in) ? mp_obj_str_get_str(owner_in) : NULL;
    return mp_obj_new_bool(tg_dev_held_by(mp_obj_str_get_str(name_in), owner));
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_dev_held_by_obj, py_dev_held_by);

static mp_obj_t py_dev_count(void)
{
    return mp_obj_new_int(tg_dev_count());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_dev_count_obj, py_dev_count);

/* info() -> [(name, owner, refs), ...] so an application can see who holds what. */
static mp_obj_t py_dev_info(void)
{
    char names[TG_DEV_MAX][TG_DEV_NAME_MAX];
    char owners[TG_DEV_MAX][TG_DEV_OWNER_MAX];
    int refs[TG_DEV_MAX];
    int ups[TG_DEV_MAX];
    const int n = tg_dev_snapshot(names, owners, refs, ups, TG_DEV_MAX);
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (int i = 0; i < n; i++) {
        mp_obj_t item[3] = {
            mp_obj_new_str(names[i], strlen(names[i])),
            mp_obj_new_str(owners[i], strlen(owners[i])),
            mp_obj_new_int(refs[i]),
        };
        mp_obj_t tup = mp_obj_new_tuple(3, item);
        mp_obj_list_append(list, tup);
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_dev_info_obj, py_dev_info);

static const mp_rom_map_elem_t dev_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_dev) },
    { MP_ROM_QSTR(MP_QSTR_acquire), MP_ROM_PTR(&py_dev_acquire_obj) },
    { MP_ROM_QSTR(MP_QSTR_release), MP_ROM_PTR(&py_dev_release_obj) },
    { MP_ROM_QSTR(MP_QSTR_held_by), MP_ROM_PTR(&py_dev_held_by_obj) },
    { MP_ROM_QSTR(MP_QSTR_count), MP_ROM_PTR(&py_dev_count_obj) },
    { MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_dev_info_obj) },
};
static MP_DEFINE_CONST_DICT(dev_globals, dev_globals_table);

const mp_obj_module_t tg_dev_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&dev_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_dev, tg_dev_module);
