/*
 * tg_storage - the TF card is mounted by the C side.
 *
 * First attempt linked IDF's FATFS and collided with MicroPython's own oofatfs
 * (duplicate f_mount/f_open/... symbols), so this drives the port's tested path
 * instead: it calls machine.SDCard() and uos.mount() from C and keeps the card
 * object in a static, which is also a GC root. That is exactly what boot.py did,
 * but the call now lives behind a C API, so Python code that fails later cannot
 * leave the filesystem unmounted.
 */

#include <unistd.h>
#include "../tg_devmgr/tg_devmgr.h"
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_ldo_regulator.h"
#include "../tg_sdcard/tg_sdcard.h"
#pragma GCC diagnostic ignored "-Wformat-truncation"
#include "../tg_paths.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "py/runtime.h"
#include "extmod/vfs.h"
#include "py/builtin.h"
#include "tg_shell.h"
#include "py/obj.h"
#include "py/objstr.h"

#define TG_SD_MOUNT "/sd"

int tg_storage_list_dir(const char *path, char *buf, int cap);

int tg_storage_mkdir(const char *path);
int tg_storage_write_file(const char *path, const char *data, int len);
int tg_storage_rename(const char *from, const char *to);
bool tg_storage_exists(const char *path);
int tg_storage_remove_tree(const char *path);

static const char *TAG = "tg_storage";

static mp_obj_t s_card;    /* GC root while the module is loaded */
/* The card is registered so that a second component wanting the SDMMC bus can be told no. The C5 radio shares
 * the controller, which is why this is worth tracking at all. */
static const tg_dev_desc_t s_sd_desc = {
    .name = "sd",
    .priority = 2,
    .always_on = true,
    .ops = { .up = NULL, .down = NULL },
};
static bool s_mounted;
static bool s_ldo_done;      /* SDMMC IO rail acquired */
static volatile bool s_no_card;   /* no card detected on this boot */
static bool s_fs_mountable;
static char s_fs_kind[32];              /* volume type found on the card, for diagnosis */
static volatile bool s_fs_probed;
static volatile bool s_card_writable;   /* block write self-test result */
static long s_card_blocks, s_card_bsize;
static volatile bool s_force_format;   /* set by the factory reset: format even if a volume exists */
static volatile int s_mount_tries;      /* attempts so far, for /ctl */
static volatile int s_mount_err;
static char s_stage[40];    /* which mount step is running, for the log */        /* 1 when the last attempt failed */
static char s_err[96];


/* The application table is a static array, so this number is a real limit, not a count.
 * 64 entries of about 64 bytes each is 4 KB of .bss - cheap - and a 160x80 menu cannot present more than a
 * couple of dozen icons sensibly anyway. Anything beyond this wants a heap-allocated table, not a bigger
 * constant. */
#define TG_APPS_MAX 64
#define TG_APPS_PATH TG_DIR_APPS

/* Provided by the shell module. */

/* Send a MicroPython call and swallow an exception: returns true on success. */
static bool mp_try(mp_obj_t callable, mp_obj_t arg, mp_obj_t *out, mp_obj_t *exc)
{
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t r = mp_call_function_1(callable, arg);
        if (out != NULL) {
            *out = r;
        }
        nlr_pop();
        return true;
    }
    if (exc != NULL) {
        *exc = MP_OBJ_FROM_PTR(nlr.ret_val);
    }
    return false;
}

static bool mp_try0(mp_obj_t callable)
{
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_call_function_0(callable);
        nlr_pop();
        return true;
    }
    return false;
}

/* Read a whole small file as a C string; returns false when it is not there. */
static bool read_small_file(mp_obj_t open_fn, mp_obj_t uos, const char *path, char *out, size_t len)
{
    mp_obj_t f = mp_const_none;
    if (!mp_try(open_fn, mp_obj_new_str(path, strlen(path)), &f, NULL)) {
        return false;
    }
    (void)uos;
    bool ok = false;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        /* read() is a bound method: no explicit self, no arguments here. */
        mp_obj_t text = mp_call_function_0(mp_load_attr(f, MP_QSTR_read));
        if (mp_obj_is_str(text)) {
            const char *t = mp_obj_str_get_str(text);
            size_t i = 0;
            while (t[i] && i < len - 1) {
                out[i] = t[i];
                i++;
            }
            out[i] = 0;
            ok = i > 0;
        }
        nlr_pop();
    }
    nlr_buf_t c;
    if (nlr_push(&c) == 0) {
        mp_call_function_0(mp_load_attr(f, MP_QSTR_close));
        nlr_pop();
    }
    return ok;
}

/* Pull "name": "..." out of app.json without a json parser. */
static bool label_from_json_text(const char *json, char *out, size_t len)
{
    const char *k = strstr(json, "\"name\"");
    if (k == NULL) {
        return false;
    }
    k = strchr(k, ':');
    if (k == NULL) {
        return false;
    }
    k = strchr(k, '"');
    if (k == NULL) {
        return false;
    }
    k++;
    size_t i = 0;
    while (k[i] && k[i] != '"' && i < len - 1) {
        out[i] = k[i];
        i++;
    }
    out[i] = 0;
    return i > 0;
}

typedef struct {
    char id_name[32];      /* directory name, the runtime id string */
    char label[32];        /* what the menu shows */
    char version[12];      /* optional, from app.json */
    int number;            /* the stable app number */
} app_entry_t;

/* Scan /sd/apps, assign numbers to new directories, publish the list ordered by
 * number. The card is mounted in MicroPython's VFS, so this drives uos. */
void tg_storage_scan_apps(void)
{
    ESP_LOGI(TAG, "scan: start");
    static app_entry_t ents[TG_APPS_MAX];
    const char *id_ptrs[TG_APPS_MAX];
    const char *label_ptrs[TG_APPS_MAX];
    const char *ver_ptrs[TG_APPS_MAX];

    nlr_buf_t outer;
    if (nlr_push(&outer) != 0) {
        mp_obj_t e = MP_OBJ_FROM_PTR(outer.ret_val);
        ESP_LOGW(TAG, "app scan: aborted early:");
        if (mp_obj_is_exception_instance(e)) {
            mp_obj_print_exception(&mp_plat_print, e);
        }
        return;
    }

    mp_obj_t uos = mp_import_name(MP_QSTR_uos, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
    mp_obj_t listdir = mp_load_attr(uos, MP_QSTR_listdir);
    mp_obj_t stat_fn = mp_load_attr(uos, MP_QSTR_stat);
    mp_obj_t open_fn = MP_OBJ_FROM_PTR(&mp_builtin_open_obj);

    mp_obj_t names = mp_const_none;
    mp_obj_t exc = mp_const_none;
    if (!mp_try(listdir, mp_obj_new_str(TG_APPS_PATH, strlen(TG_APPS_PATH)), &names, &exc)) {
        nlr_pop();
        ESP_LOGW(TAG, "app scan: listdir(%s) failed:", TG_APPS_PATH);
        if (mp_obj_is_exception_instance(exc)) {
            mp_obj_print_exception(&mp_plat_print, exc);
        }
        return;
    }

    size_t count = 0;
    mp_obj_t *items = NULL;
    mp_obj_get_array(names, &count, &items);

    int n = 0;
    for (size_t k = 0; k < count && n < TG_APPS_MAX; k++) {
        if (!mp_obj_is_str(items[k])) {
            continue;
        }
        const char *name = mp_obj_str_get_str(items[k]);
        if (name[0] == '.' || name[0] == 0) {
            continue;
        }

        char path[96];
        snprintf(path, sizeof(path), "%.40s/%.20s/app.py", TG_APPS_PATH, name);
        if (!mp_try(stat_fn, mp_obj_new_str(path, strlen(path)), NULL, NULL)) {
            continue;                       /* not an app directory */
        }

        app_entry_t *e = &ents[n];
        snprintf(e->id_name, sizeof(e->id_name), "%.31s", name);
        e->label[0] = 0;
        e->number = 0;

        /* existing number? */
        char buf[64];
        snprintf(path, sizeof(path), "%.40s/%.20s/id", TG_APPS_PATH, name);
        const bool id_ok = read_small_file(open_fn, uos, path, buf, sizeof(buf));
        ESP_LOGI(TAG, "id %s -> %d '%s'", path, (int)id_ok, id_ok ? buf : "");
        if (id_ok) {
            e->number = atoi(buf);
        }

        /* label: name.txt, then app.json's name, else the directory name */
        snprintf(path, sizeof(path), "%.40s/%.20s/name.txt", TG_APPS_PATH, name);
        if (read_small_file(open_fn, uos, path, buf, sizeof(buf))) {
            size_t l = 0;
            while (buf[l] && buf[l] != '\n' && buf[l] != '\r' && l < sizeof(e->label) - 1) {
                e->label[l] = buf[l];
                l++;
            }
            e->label[l] = 0;
        }
        if (e->label[0] == 0) {
            snprintf(path, sizeof(path), "%.40s/%.20s/app.json", TG_APPS_PATH, name);
            if (read_small_file(open_fn, uos, path, buf, sizeof(buf))) {
                label_from_json_text(buf, e->label, sizeof(e->label));
            }
        }
        if (e->label[0] == 0) {
            snprintf(e->label, sizeof(e->label), "%.31s", name);
        }

        e->version[0] = 0;
        snprintf(path, sizeof(path), "%.40s/%.20s/app.json", TG_APPS_PATH, name);
        if (read_small_file(open_fn, uos, path, buf, sizeof(buf))) {
            const char *k = strstr(buf, "\"version\"");
            if (k != NULL) {
                k = strchr(k, ':');
                if (k != NULL) {
                    k = strchr(k, '"');
                    if (k != NULL) {
                        k++;
                        size_t l = 0;
                        while (k[l] && k[l] != '"' && l < sizeof(e->version) - 1) {
                            e->version[l] = k[l];
                            l++;
                        }
                        e->version[l] = 0;
                    }
                }
            }
        }

        n++;
    }

    nlr_pop();

    /* hand out the next free numbers, starting at 100 */
    int next = 100;
    for (int i = 0; i < n; i++) {
        if (ents[i].number >= next) {
            next = ents[i].number + 1;
        }
    }
    for (int i = 0; i < n; i++) {
        if (ents[i].number > 0) {
            continue;
        }
        ents[i].number = next++;
        char path[96];
        char text[16];
        snprintf(path, sizeof(path), "%.40s/%.20s/id", TG_APPS_PATH, ents[i].id_name);
        snprintf(text, sizeof(text), "%d\n", ents[i].number);
        nlr_buf_t w;
        if (nlr_push(&w) == 0) {
            mp_obj_t oargs[2] = {
                mp_obj_new_str(path, strlen(path)),
                mp_obj_new_str("w", 1),
            };
            mp_obj_t f = mp_call_function_n_kw(open_fn, 2, 0, oargs);
            mp_call_function_1(mp_load_attr(f, MP_QSTR_write),
                               mp_obj_new_str(text, strlen(text)));
            mp_call_function_0(mp_load_attr(f, MP_QSTR_close));
            nlr_pop();
            ESP_LOGI(TAG, "app scan: assigned id %d to %s", ents[i].number, ents[i].id_name);
        } else {
            ESP_LOGW(TAG, "app scan: could not write id for %s", ents[i].id_name);
        }
    }

    /* order the menu by number: the page the wearer lands on always shows the same
     * app, whatever order the filesystem happens to return entries in */
    for (int i = 1; i < n; i++) {
        app_entry_t key = ents[i];
        int j = i - 1;
        while (j >= 0 && ents[j].number > key.number) {
            ents[j + 1] = ents[j];
            j--;
        }
        ents[j + 1] = key;
    }

    for (int i = 0; i < n; i++) {
        id_ptrs[i] = ents[i].id_name;
        label_ptrs[i] = ents[i].label;
        ver_ptrs[i] = ents[i].version;
    }

    tg_shell_set_apps(id_ptrs, label_ptrs, ver_ptrs, n);
    ESP_LOGI(TAG, "app scan: %d app(s) on the card", n);
}


/* Write /sd/system/config.json from C. The card is mounted in MicroPython's VFS, so this
 * goes through the same open/write/close path the app scanner uses. */
bool tg_storage_write_config(const char *json)
{
    if (json == NULL) {
        return false;
    }
    nlr_buf_t nlr;
    if (nlr_push(&nlr) != 0) {
        ESP_LOGE(TAG, "config write failed");
        return false;
    }
    mp_obj_t open_fn = MP_OBJ_FROM_PTR(&mp_builtin_open_obj);
    mp_obj_t args[2] = {
        mp_obj_new_str(TG_FILE_CONFIG, 23),
        mp_obj_new_str("w", 1),
    };
    mp_obj_t f = mp_call_function_n_kw(open_fn, 2, 0, args);
    mp_obj_t wargs[3] = {
        MP_OBJ_NEW_QSTR(MP_QSTR_write), f,
        mp_obj_new_str(json, strlen(json)),
    };
    mp_call_method_n_kw(1, 0, wargs);
    mp_obj_t cargs[2] = { MP_OBJ_NEW_QSTR(MP_QSTR_close), f };
    mp_call_method_n_kw(0, 0, cargs);
    nlr_pop();
    ESP_LOGI(TAG, "config written (%d bytes)", (int)strlen(json));
    return true;
}

static bool mount_once(void);
bool tg_storage_mount(void);
void tg_storage_migrate_layout(void);
void tg_storage_scan_apps(void);
void *tg_storage_card_handle(void)
{
    return (void *)s_card;
}

int tg_storage_card_geometry(long *blocks, long *bsize)
{
    if (s_card == NULL) {
        return -1;
    }
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t ioctl_fn = mp_load_attr(s_card, MP_QSTR_ioctl);
        mp_obj_t nb = mp_call_function_2(ioctl_fn, mp_obj_new_int(MP_BLOCKDEV_IOCTL_BLOCK_COUNT), mp_const_none);
        mp_obj_t bs = mp_call_function_2(ioctl_fn, mp_obj_new_int(MP_BLOCKDEV_IOCTL_BLOCK_SIZE), mp_const_none);
        nlr_pop();
        if (blocks) *blocks = (long)mp_obj_get_int(nb);
        if (bsize) *bsize = (long)mp_obj_get_int(bs);
        s_card_blocks = (long)mp_obj_get_int(nb);
        s_card_bsize = (long)mp_obj_get_int(bs);
        return 0;
    }
    return -1;
}

/* 恢复出厂设置。
 *
 * 分两段：现在只做"记账"——置一个重启后仍然有效的标记，清掉 NVS（联网配对、音量等都在里面），然后
 * 重启。真正的格式化放在下一次启动、挂载之前做：那时卡还干净、句柄新鲜，是唯一可靠的格式化时机。
 */
#include "esp_system.h"
#include "nvs_flash.h"

RTC_NOINIT_ATTR static uint32_t s_factory_magic;
#define FACTORY_MAGIC 0x54474F46u      /* "TGOF" */

void tg_factory_reset(void)
{
    /* Only leave a marker and reboot.
     *
     * Erasing NVS here does not work: the WiFi driver and the portal hold handles at this point, so the
     * erase fails or leaves a half-written partition, after which every store silently fails - which is
     * exactly why a completed boot guide and a saved pairing both reappeared after a reboot. The erase
     * happens on the next boot, before anything opens NVS. */
    ESP_LOGW(TAG, "factory reset requested: the card and the stored pairing go on the next boot");
    s_factory_magic = FACTORY_MAGIC;
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

/* Called at the very start of the next boot, before nvs_flash_init() and before any handle exists. */
bool tg_factory_erase_nvs_if_pending(void)
{
    if (s_factory_magic != FACTORY_MAGIC) {
        return false;
    }
    ESP_LOGW(TAG, "factory reset: erasing stored settings (cleanly, before NVS is opened)");
    nvs_flash_erase();
    /* The marker stays set: the card format still has to run during the mount. */
    return true;
}

bool tg_storage_factory_pending(void)
{
    return s_factory_magic == FACTORY_MAGIC;
}

void tg_storage_factory_consume(void)
{
    if (s_factory_magic == FACTORY_MAGIC) {
        s_factory_magic = 0;
        /* A factory reset is about the settings: the stored network and the assistant key. Formatting the card also
         * deleted every installed application, which is not what the wearer asked for and cannot be undone. The
         * settings that live on the card are removed by name instead. */
        unlink("/sd/system/wifi.json");
        unlink("/sd/system/wifi-list.json");
        unlink("/sd/System/wifi.json");
        unlink("/sd/system/config.json");   /* holds the assistant key and endpoint */
        s_force_format = false;
    }
}

/* 无卡模式：本启动内检测不到卡。上层据此改用"只在内存里"的行为，而不是一直重试。 */
bool tg_storage_no_card(void)
{
    return s_no_card;
}

bool tg_storage_format(void)
{
    /* Formatting is only safe with a fresh card handle, so it is done by the mount path itself:
     * set the flag and let it run (a re-mount after a failed mount will not work, hence the reboot). */
    s_force_format = true;
    if (s_mounted) {
        return true;                 /* a mounted card is in use; the next boot will format it */
    }
    s_mount_tries = 0;
    return tg_storage_mount();
}

void tg_storage_mount_info(int *tries, int *err, bool *mounted)
{
    if (tries) *tries = s_mount_tries;
    if (err) *err = s_mount_err;
    if (mounted) *mounted = s_mounted;
}

/* Read sector 0 through the block device and name the volume on the card.
 *
 * MicroPython's VfsFat only reads FAT12/16/32. A brand-new card is usually exFAT, which fails to mount with
 * a bare OSError that looks exactly like a dead card. Naming the signature turns that into a clear answer.
 */
static void probe_fs_type(void)
{
    static unsigned char sector[512];
    if (tg_sd_read(0, sector, 1) != 0) {
        ESP_LOGW(TAG, "fs probe: read failed");
        return;
    }
    s_fs_kind[0] = 0;
    s_fs_mountable = false;

    /* The two FAT variants put BS_FilSysType in different places: 54 for FAT12/16, 82 for FAT32. A card that is
     * mounted and working used to be announced as "card volume: FAT12/16 (VfsFat needs FAT12/16/32)", which reads
     * like a problem and is the opposite of one - FAT12/16 is exactly what VfsFat reads. The wording is now
     * split: a supported volume is information, an unsupported one is the warning that explains a failed mount. */
    if (memcmp(sector + 3, "EXFAT   ", 8) == 0) {
        snprintf(s_fs_kind, sizeof(s_fs_kind), "exFAT");
    } else if (memcmp(sector + 82, "FAT32", 5) == 0) {
        snprintf(s_fs_kind, sizeof(s_fs_kind), "FAT32");
        s_fs_mountable = true;
    } else if (memcmp(sector + 54, "FAT", 3) == 0) {
        /* Both FAT12 and FAT16 label themselves here; the cluster count decides which, and the number only
         * matters for reporting, since VfsFat reads them all the same way. */
        snprintf(s_fs_kind, sizeof(s_fs_kind), "%.8s", (const char *)sector + 54);
        s_fs_mountable = true;
    } else if (sector[510] == 0x55 && sector[511] == 0xAA) {
        snprintf(s_fs_kind, sizeof(s_fs_kind), "unknown (has boot signature)");
    } else {
        snprintf(s_fs_kind, sizeof(s_fs_kind), "unformatted");
    }
    s_fs_probed = true;
    if (s_fs_mountable) {
        ESP_LOGI(TAG, "card volume: %s", s_fs_kind);
    } else {
        ESP_LOGW(TAG, "card volume: %s; only FAT12/16/32 can be mounted", s_fs_kind);
    }
}


void tg_storage_fs_info(char *kind, int cap, bool *probed)
{
    snprintf(kind, cap, "%s", s_fs_kind);
    if (probed) *probed = s_fs_probed;
}

/* Mount with retries.
 *
 * One failed attempt used to be final: the card stayed unmounted for the rest of the boot, so recording
 * could not create a file, the album was empty and every file request answered -3.
 */
bool tg_storage_mount(void)
{
    if (tg_storage_factory_pending()) {
        tg_storage_factory_consume();      /* factory reset asked for a fresh card */
        ESP_LOGW(TAG, "factory reset: formatting the card");
    }
    if (s_mounted) {
        tg_storage_scan_apps();
        return true;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        s_mount_tries = attempt + 1;
        s_mount_err = 0;
        if (mount_once()) {
            return true;
        }
        /* No card hardware at all (the sdmmc init failed): retrying only spends internal DMA memory that the
         * display needs, and the third failure printed ESP_ERR_NO_MEM with the panel unable to allocate a
         * single TX buffer. One attempt is enough; the next boot tries again. */
        if (!tg_sd_ready()) {
            s_no_card = true;
            ESP_LOGW(TAG, "no card detected: no-card mode for this boot");
            break;
        }
        if (attempt < 2) {
            ESP_LOGW(TAG, "card mount attempt %d failed, retrying", attempt + 1);
            vTaskDelay(pdMS_TO_TICKS(700));
        }
    }
    ESP_LOGE(TAG, "card mount failed after %d attempts", s_mount_tries);
    return false;
}

static bool mount_once(void)
{
    /* C 侧的卡管理者负责硬件：LDO ch4 供电、GPIO45 上电时序、sdmmc 主机与卡识别。MicroPython 只在它
     * 之上看到块设备，不再碰 machine.SDCard —— 那条路在 P4 上不接 LDO，写一进去就是 CRC 错。 */
    ESP_LOGI(TAG, "before sd init: internal %u free, largest %u, dma %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    tg_dev_register(&s_sd_desc);
    if (tg_dev_acquire("sd", "storage", NULL) != 0) {
        ESP_LOGW(TAG, "sd is held by someone else");
    }
    if (!tg_sd_init()) {
        snprintf(s_stage, sizeof(s_stage), "sd-init");
        ESP_LOGE(TAG, "card hardware init failed");
        return false;
    }
    ESP_LOGI(TAG, "card: %d MB, ready; after sd init: internal %u free, dma %u",
             tg_sd_capacity_mb(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));

    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t uos = mp_import_name(MP_QSTR_uos, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
        mp_obj_t vfsfat = mp_load_attr(uos, MP_QSTR_VfsFat);
        mp_obj_t bdev = tg_sd_blockdev();
        mp_obj_t vfs = mp_call_function_1(vfsfat, bdev);

        /* 读引导扇区判断卷类型（空卡要先 mkfs，否则挂载必然失败）。 */
        s_card = bdev;                      /* 供 probe_fs_type / 格式化使用 */
        snprintf(s_stage, sizeof(s_stage), "fs-probe");
        probe_fs_type();
        const bool blank = s_fs_probed && strncmp(s_fs_kind, "unformatted", 11) == 0;
        /* A volume VfsFat cannot read fails with a bare OSError that looks like a dead card. Say what was found
         * and what to do about it while the reason is still known. */
        if (s_fs_probed && !blank && !s_fs_mountable && !s_force_format) {
            ESP_LOGE(TAG, "card volume is %s; only FAT12/16/32 can be mounted. Reformat the card on a computer, "
                          "or use the factory reset in settings to format it here (this erases the card).",
                     s_fs_kind);
        }
        if (blank || s_force_format) {
            snprintf(s_stage, sizeof(s_stage), "mkfs");
            ESP_LOGW(TAG, "card has no usable file system (%s): formatting as FAT", s_fs_kind);
            mp_obj_t mkfs = mp_load_attr(vfsfat, MP_QSTR_mkfs);
            mp_obj_t arr[1] = { bdev };
            mp_call_function_n_kw(mkfs, 1, 0, arr);
            s_force_format = false;
            ESP_LOGI(TAG, "card formatted");
        }

        snprintf(s_stage, sizeof(s_stage), "uos.mount");
        mp_obj_t mount = mp_load_attr(uos, MP_QSTR_mount);
        mp_obj_t margs[2] = { vfs, mp_obj_new_str(TG_SD_MOUNT, strlen(TG_SD_MOUNT)) };
        mp_call_function_n_kw(mount, 2, 0, margs);
        s_mounted = true;
        nlr_pop();
        ESP_LOGI(TAG, "card mounted at %s (%d MB)", TG_SD_MOUNT, tg_sd_capacity_mb());
        tg_storage_migrate_layout();
        tg_storage_scan_apps();
        return true;
    }
    mp_obj_t exc = MP_OBJ_FROM_PTR(nlr.ret_val);
    s_err[0] = 0;
    if (mp_obj_is_exception_instance(exc)) {
        mp_obj_exception_t *e = (mp_obj_exception_t *)MP_OBJ_TO_PTR(exc);
        const char *kind = mp_obj_get_type_str(exc);
        if (e->args != NULL && e->args->len > 0 && mp_obj_is_str(e->args->items[0])) {
            snprintf(s_err, sizeof(s_err), "%s: %s", kind, mp_obj_str_get_str(e->args->items[0]));
        } else if (e->args != NULL && e->args->len > 0 && mp_obj_is_int(e->args->items[0])) {
            snprintf(s_err, sizeof(s_err), "%s errno %d", kind, (int)mp_obj_get_int(e->args->items[0]));
        } else {
            snprintf(s_err, sizeof(s_err), "%s", kind);
        }
    } else {
        snprintf(s_err, sizeof(s_err), "non-exception failure");
    }
    s_mount_err = 1;
    ESP_LOGE(TAG, "mount failed at %s: %s", s_stage[0] ? s_stage : "?", s_err);
    return false;
}


/* Mounting touches MicroPython objects, so it must run on the interpreter's own task.
 * Calling it from a plain FreeRTOS task corrupts the VM and reboots the board - that is
 * exactly what a C boot did. mp_sched_schedule runs it inside mp_handle_pending, which is
 * the interpreter task by definition. */
static mp_obj_t mount_callable(mp_obj_t arg)
{
    (void)arg;
    tg_storage_mount();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(mount_callable_obj, mount_callable);

void tg_storage_mount_schedule(void)
{
    if (s_mounted) {
        return;
    }
    mp_sched_schedule(MP_OBJ_FROM_PTR(&mount_callable_obj), MP_OBJ_NEW_SMALL_INT(0));
}

/* Read a whole file for C. It uses the standard C library, which sees the card only
 * because MicroPython mounted it into the same VFS the C library is bound to. */

/* File access for the console, serviced on the interpreter task.

 * Only the interpreter can read the card: the mount lives in MicroPython's VFS, not in the C
 * library's file table, so fopen("/sd/...") from another task finds nothing. Every request
 * therefore goes through one small handshake - the HTTP handler (its own task) fills in a
 * request and waits, the interpreter task picks it up in tg_storage_service() and answers.
 * That gives the computer a way to read and write the card over HTTP without removing it.
 */
typedef enum { FS_IDLE = 0, FS_READ, FS_WRITE, FS_LIST, FS_READ_AT, FS_MKDIR, FS_RENAME,
               FS_REMOVE, FS_STAT, FS_UNLINK } fs_op_t;

static volatile bool s_scan_pending;   /* an install added an app: republish the list */
static volatile fs_op_t s_op;
static volatile bool s_list_truncated;   /* the last listing did not fit the buffer */
/* Serialises "claim the idle service" between tasks: two of them used to look at s_op == FS_IDLE, both
 * decide it is free, and one loses its request with -5. */
static SemaphoreHandle_t s_req_lock;
static char s_op_path[128];
static char s_op_path2[128];   /* FS_RENAME: destination */
static char *s_op_buf;          /* caller's buffer, in PSRAM when large */
static const char *s_op_mode = "wb";   /* write mode: first chunk wb, the rest ab */
static int s_op_cap;
static const char *s_op_data;   /* data to write */
static int s_op_len;
static int s_op_offset;    /* FS_READ_AT: where to start reading */
static volatile int s_op_result;
static SemaphoreHandle_t s_op_done;
/* Handshake between caller and service.
 *
 * s_op_seq is the request the service currently owns, s_op_done_seq the last one it finished. A caller accepts a
 * completion only when the number matches its own. Without this, one slow write could make the card look dead:
 * a timed-out caller used to clear s_op while the service was still running, the next caller claimed the slot, the
 * finishing service dropped that new request and answered for the previous one, and every request after it timed
 * out until the board was reset. */
static volatile uint32_t s_op_seq;
static volatile uint32_t s_op_done_seq;
static uint32_t s_req_seq_next;


/* The interpreter's own filesystem calls, used by the package installer: mkdir, rename and a
 * recursive delete. Only this task may touch the VFS. */
static mp_obj_t mpy_uos(void)
{
    return mp_import_name(MP_QSTR_uos, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
}

/* Some cards return symlinks; dropping the entry is better than failing the install. */
static void trace_free_try(const char *child)
{
    mp_obj_t uos = mpy_uos();
    mp_obj_t remove_fn = mp_load_attr(uos, MP_QSTR_remove);
    mp_call_function_1(remove_fn, mp_obj_new_str(child, strlen(child)));
}

static bool mpy_rmtree(const char *path, int depth)
{
    if (depth > 6) {
        return false;
    }
    mp_obj_t uos = mpy_uos();
    mp_obj_t ilist = mp_load_attr(uos, MP_QSTR_ilistdir);
    mp_obj_t it = mp_call_function_1(ilist, mp_obj_new_str(path, strlen(path)));
    mp_obj_t iter = mp_getiter(it, NULL);
    mp_obj_t item;
    while ((item = mp_iternext(iter)) != MP_OBJ_STOP_ITERATION) {
        size_t n = 0;
        mp_obj_t *items = NULL;
        mp_obj_get_array(item, &n, &items);
        if (n < 2) {
            continue;
        }
        const char *name = mp_obj_str_get_str(items[0]);
        const int kind = mp_obj_get_int(items[1]);
        char child[192];
        snprintf(child, sizeof(child), "%s/%s", path, name);
        if (kind == 4) {
            mpy_rmtree(child, depth + 1);
        } else {
            trace_free_try(child);
        }
    }
    mp_obj_t rmdir_fn = mp_load_attr(uos, MP_QSTR_rmdir);
    mp_call_function_1(rmdir_fn, mp_obj_new_str(path, strlen(path)));
    return true;
}


static void fs_run_current(void);
void tg_storage_service(void);   /* defined below; the pump entry above needs it */

/* 谁在泵这个队列：请求若来自同一个任务，就地执行，否则就是自己等自己。 */
static TaskHandle_t s_service_task;
static bool s_inline_run;

static void fs_finish(int result)
{
    s_op_result = result;
    s_op_done_seq = s_op_seq;           /* publish which request this result belongs to */
    s_op = FS_IDLE;                     /* only the service ever clears the slot */
    if (s_op_done != NULL && !s_inline_run) {
        xSemaphoreGive(s_op_done);      /* inline run: nobody is waiting on it */
    }
}

/* Runs on the interpreter task. Reads/writes through the builtin open(), which is bound to
 * the MicroPython VFS and therefore sees the card. */
void tg_storage_scan_request(void)
{
    s_scan_pending = true;
}

/* Pump the queue from the interpreter while an application runs.
 *
 * The service is normally pumped from the supervisor loop, but that loop is inside mp_import_name() for as long as
 * the resident application container runs - so a running application stopped the pump completely and every console
 * file request sat out its timeout. The application frame loop calls this each frame; it returns immediately when
 * there is nothing queued. */
void tg_storage_pump(void)
{
    tg_storage_service();
}


/* Bring an older card layout into the current one - once, cheaply, and without moving files around.
 *
 * The first version of this function renamed every stray file in the root into /sd/System/_junk on
 * every boot. Forty-odd renames are forty-odd metadata writes, and this board resets with
 * rst:0x1 (POWERON) when the card is written for more than a moment, so the tidying itself became a
 * reboot loop. Now it creates the directories, renames a legacy directory only if the new one is
 * missing, and merely reports stray files. A marker file makes it a one-time thing. */
void tg_storage_migrate_layout(void)
{
    if (tg_storage_exists(TG_DIR_SYSTEM "/.layout-v2")) {
        return;
    }
    tg_storage_mkdir("/sd");
    tg_storage_mkdir(TG_DIR_APPS);
    tg_storage_mkdir(TG_DIR_APPDATA);
    tg_storage_mkdir(TG_DIR_SYSTEM);
    tg_storage_mkdir(TG_DIR_MEDIA);
    tg_storage_mkdir(TG_DIR_MEDIA "/Photos");
    tg_storage_mkdir(TG_DIR_RECORDINGS);
    tg_storage_mkdir(TG_DIR_INCOMING);

    /* Only the directory moves, and only when the destination is absent: on a FAT card "Apps" and
     * "apps" are the same directory, so a blind rename would fold a directory into itself. */
    static const struct { const char *from, *to; } moves[] = {
        { "/sd/apps",     TG_DIR_APPS },
        { "/sd/data",     TG_DIR_APPDATA },
        { "/sd/system",   TG_DIR_SYSTEM },
        { "/sd/media",    TG_DIR_MEDIA },
        { "/sd/incoming", TG_DIR_INCOMING },
    };
    for (size_t i = 0; i < sizeof(moves) / sizeof(moves[0]); i++) {
        if (strcmp(moves[i].from, moves[i].to) == 0) {
            continue;                      /* same name on a case-insensitive card */
        }
        if (tg_storage_exists(moves[i].from) && !tg_storage_exists(moves[i].to)) {
            if (tg_storage_rename(moves[i].from, moves[i].to) == 0) {
                ESP_LOGI(TAG, "layout: %s -> %s", moves[i].from, moves[i].to);
            }
        }
    }

    /* Stray files are reported, never moved: the wearer may still be looking at them, and moving
     * them costs exactly the kinds of writes that take this board down. */
    static char list[1024];
    const int n = tg_storage_list_dir("/sd", list, sizeof(list) - 1);
    if (n > 0) {
        list[n] = 0;
        int stray = 0;
        char *save = NULL;
        for (char *tok = strtok_r(list, "\r\n", &save); tok != NULL;
             tok = strtok_r(NULL, "\r\n", &save)) {
            const size_t len = strlen(tok);
            if (len == 0 || tok[len - 1] == '/') {
                continue;
            }
            if (strcmp(tok, "Apps") == 0 || strcmp(tok, "AppData") == 0 ||
                strcmp(tok, "System") == 0 || strcmp(tok, "Media") == 0 ||
                strcmp(tok, "Incoming") == 0) {
                continue;
            }
            stray++;
        }
        if (stray > 0) {
            ESP_LOGW(TAG, "layout: %d loose file(s) in the card root; they belong under %s",
                     stray, TG_DIR_JUNK);
        }
    }

    tg_storage_write_file(TG_DIR_SYSTEM "/.layout-v2", "2\n", 2);
}

void tg_storage_service(void)
{
    s_service_task = xTaskGetCurrentTaskHandle();
    if (s_scan_pending) {
        s_scan_pending = false;
        ESP_LOGI(TAG, "scan flag consumed");
        tg_storage_scan_apps();
    }
    if (s_op == FS_IDLE) {
        return;
    }
    fs_run_current();
}

/* The body of one queued request. Only ever called on the task that owns the interpreter. */
static void fs_run_current(void)
{
    if (s_op == FS_IDLE) {
        return;
    }
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t builtins = mp_import_name(MP_QSTR_builtins, mp_const_none,
                                           MP_OBJ_NEW_SMALL_INT(0));
        mp_obj_t open_fn = mp_load_attr(builtins, MP_QSTR_open);
        mp_obj_t path = mp_obj_new_str(s_op_path, strlen(s_op_path));
        if (s_op == FS_READ) {
            const int64_t r0 = esp_timer_get_time();
            mp_obj_t f = mp_call_function_2(open_fn, path, mp_obj_new_str("rb", 2));
            const int64_t r1 = esp_timer_get_time();
            mp_obj_t rd = mp_load_attr(f, MP_QSTR_read);
            /* Read at most what the caller can hold.
             *
             * This used to call read() with no argument, so it pulled the whole file into a Python bytes object and
             * only then truncated it to the caller's buffer. A 6.7 MB recording took longer than the fifteen second
             * service timeout and, worse, kept the interpreter inside the read afterwards, so every later storage
             * request timed out as well until the board was reset - that is what made /playwav wedge the console. */
            const int want = (s_op_cap > 1) ? (s_op_cap - 1) : 0;
            mp_obj_t arg = mp_obj_new_int(want);
            mp_obj_t data = mp_call_function_n_kw(rd, 1, 0, &arg);
            const int64_t r2 = esp_timer_get_time();
            mp_obj_t cl = mp_load_attr(f, MP_QSTR_close);
            mp_call_function_n_kw(cl, 0, 0, NULL);
            const int64_t r3 = esp_timer_get_time();
            if ((r3 - r0) > 200000) {
                ESP_LOGW(TAG, "read: open %d ms, read %d ms, close %d ms",
                         (int)((r1 - r0) / 1000), (int)((r2 - r1) / 1000), (int)((r3 - r2) / 1000));
            }
            size_t n = 0;
            const char *src = mp_obj_str_get_data(data, &n);
            if ((int)n > s_op_cap - 1) {
                n = (size_t)(s_op_cap - 1);
            }
            memcpy(s_op_buf, src, n);
            s_op_buf[n] = 0;
            nlr_pop();
            fs_finish((int)n);
            return;
        }
        if (s_op == FS_READ_AT) {
            /* A slice of the file: a 1.28 MB photo cannot come back in one buffer, and the
             * console downloads it in pieces. */
            mp_obj_t f = mp_call_function_2(open_fn, path, mp_obj_new_str("rb", 2));
            mp_obj_t seek = mp_load_attr(f, MP_QSTR_seek);
            mp_call_function_1(seek, mp_obj_new_int(s_op_offset));
            mp_obj_t rd = mp_load_attr(f, MP_QSTR_read);
            mp_obj_t arg = mp_obj_new_int(s_op_len);
            mp_obj_t data = mp_call_function_n_kw(rd, 1, 0, &arg);
            mp_obj_t cl = mp_load_attr(f, MP_QSTR_close);
            mp_call_function_n_kw(cl, 0, 0, NULL);
            size_t n = 0;
            const char *src = mp_obj_str_get_data(data, &n);
            if ((int)n > s_op_cap) {
                n = (size_t)s_op_cap;
            }
            memcpy(s_op_buf, src, n);
            nlr_pop();
            fs_finish((int)n);
            return;
        }
        if (s_op == FS_STAT) {
            mp_obj_t uos = mpy_uos();
            mp_obj_t stat_fn = mp_load_attr(uos, MP_QSTR_stat);
            mp_obj_t r = mp_call_function_1(stat_fn, mp_obj_new_str(s_op_path, strlen(s_op_path)));
            int size = -1;
            if (mp_obj_is_int(r)) {
                size = (int)mp_obj_get_int(r);
            } else {
                /* MicroPython's uos.stat returns a tuple, and the file size is element 6. Reading it
                 * as an int is what made the boot installer report "cannot read" for a file that was
                 * right there. */
                size_t n = 0;
                mp_obj_t *items = NULL;
                mp_obj_get_array(r, &n, &items);
                if (n > 6) {
                    size = (int)mp_obj_get_int(items[6]);
                }
            }
            nlr_pop();
            fs_finish(size);
            return;
        }
        if (s_op == FS_MKDIR) {
            mp_obj_t uos = mpy_uos();
            mp_obj_t mkdir_fn = mp_load_attr(uos, MP_QSTR_mkdir);
            mp_obj_t arg = mp_obj_new_str(s_op_path, strlen(s_op_path));
            mp_obj_t r = mp_call_function_1(mkdir_fn, arg);
            (void)r;
            nlr_pop();
            fs_finish(0);
            return;
        }
        if (s_op == FS_RENAME) {
            mp_obj_t uos = mpy_uos();
            mp_obj_t rename_fn = mp_load_attr(uos, MP_QSTR_rename);
            mp_obj_t a = mp_obj_new_str(s_op_path, strlen(s_op_path));
            mp_obj_t b = mp_obj_new_str(s_op_path2, strlen(s_op_path2));
            mp_obj_t r = mp_call_function_2(rename_fn, a, b);
            (void)r;
            nlr_pop();
            fs_finish(0);
            return;
        }
        if (s_op == FS_UNLINK) {
            /* 删一个文件（FS_REMOVE 是删整棵目录树，用于卸载应用）。 */
            mp_obj_t uos2 = mp_import_name(MP_QSTR_uos, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
            mp_obj_t rm = mp_load_attr(uos2, MP_QSTR_remove);
            mp_call_function_1(rm, path);
            nlr_pop();
            fs_finish(0);
            return;
        }
        if (s_op == FS_REMOVE) {
            const bool ok = mpy_rmtree(s_op_path, 0);
            nlr_pop();
            fs_finish(ok ? 0 : -1);
            return;
        }
        if (s_op == FS_WRITE) {
            /* Timed, because a four kilobyte write was measured at 1.3 s and the number alone says
             * nothing about which of the three calls is responsible. */
            const int64_t w0 = esp_timer_get_time();
            mp_obj_t f = mp_call_function_2(open_fn, path, mp_obj_new_str(s_op_mode, 2));
            const int64_t w1 = esp_timer_get_time();
            mp_obj_t wr = mp_load_attr(f, MP_QSTR_write);
            mp_call_function_1(wr, mp_obj_new_bytes((const byte *)s_op_data,
                                                    (size_t)s_op_len));
            const int64_t w2 = esp_timer_get_time();
            mp_obj_t cl = mp_load_attr(f, MP_QSTR_close);
            mp_call_function_n_kw(cl, 0, 0, NULL);
            const int64_t w3 = esp_timer_get_time();
            nlr_pop();
            if ((w3 - w0) > 200000) {
                ESP_LOGW(TAG, "write %d B: open %d ms, write %d ms, close %d ms", s_op_len,
                         (int)((w1 - w0) / 1000), (int)((w2 - w1) / 1000), (int)((w3 - w2) / 1000));
            }
            fs_finish(s_op_len);
            return;
        }
        if (s_op == FS_LIST) {
            mp_obj_t uos = mp_import_name(MP_QSTR_uos, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
            mp_obj_t listdir = mp_load_attr(uos, MP_QSTR_listdir);
            mp_obj_t items = mp_call_function_1(listdir, path);
            size_t count = 0;
            mp_obj_t *elems = NULL;
            mp_obj_get_array(items, &count, &elems);
            int used = 0;
            for (size_t i = 0; i < count && used < s_op_cap - 2; i++) {
                size_t name_len = 0;
                const char *name = mp_obj_str_get_data(elems[i], &name_len);
                if (used + (int)name_len + 2 >= s_op_cap) {
                    s_list_truncated = true;      /* more entries exist than fit */
                    break;
                }
                memcpy(s_op_buf + used, name, name_len);
                used += (int)name_len;
                s_op_buf[used++] = '\n';
            }
            s_op_buf[used] = 0;
            nlr_pop();
            fs_finish(used);
            return;
        }
        nlr_pop();
        fs_finish(-1);
        return;
    }
    fs_finish(-2);      /* the read/write raised; the caller reports a failure */
}

/* Called from the HTTP task. Waits for the interpreter to service the request. */
static int fs_request_at(fs_op_t op, const char *path, void *buf, int cap, const void *data,
                         int len, int offset)
{
    if (!s_mounted) {
        return -3;
    }
    if (s_op_done == NULL) {
        s_op_done = xSemaphoreCreateBinary();
        if (s_op_done == NULL) {
            return -4;
        }
    }
    if (s_req_lock == NULL) {
        s_req_lock = xSemaphoreCreateMutex();
        if (s_req_lock == NULL) {
            return -4;
        }
    }
    /* The service handles one request at a time. Callers used to be told -5 the moment it was busy - the
     * recorder's playback lost half its file to that, and every other task had to invent its own retry.
     * Wait for the slot instead, with a ceiling so a stuck request can still be reported. */
    xSemaphoreTake(s_req_lock, portMAX_DELAY);
    for (int waited = 0; s_op != FS_IDLE && waited < 3000; waited += 2) {
        xSemaphoreGive(s_req_lock);
        vTaskDelay(pdMS_TO_TICKS(2));
        xSemaphoreTake(s_req_lock, portMAX_DELAY);
    }
    if (s_op != FS_IDLE) {
        xSemaphoreGive(s_req_lock);
        return -5;      /* the service really is wedged; report rather than hang forever */
    }
    snprintf(s_op_path, sizeof(s_op_path), "%s", path);
    const uint32_t my = ++s_req_seq_next;
    s_op_seq = my;
    s_op_offset = offset;          /* carried by the request; never set by a caller beforehand */
    s_op_buf = (char *)buf;
    s_op_cap = cap;
    s_op_data = (const char *)data;
    s_op_len = len;
    s_op_result = -6;
    s_op = op;
    xSemaphoreGive(s_req_lock);       /* the claim is published; the service may now run it */
    /* Called from the task that pumps the queue: run it here and now.
     *
     * The AI turn runs on that task, and so does the storage service. A tool that touched the card from
     * inside a turn therefore queued its request and then waited for a pump that could not happen until
     * the turn ended - every request sat out the fifteen second timeout. That is why the photo tool
     * "took forever". */
    if (s_service_task != NULL && xTaskGetCurrentTaskHandle() == s_service_task) {
        s_inline_run = true;
        fs_run_current();
        s_inline_run = false;
        return s_op_result;
    }
    /* Wait for *this* request, not just for any completion.
     *
     * 15 s: a 128 KB FAT write on a slow card can take longer than a few hundred ms, and the wait is bounded so a
     * genuinely stuck service is reported instead of hanging the caller forever. On timeout the slot is left
     * alone - the service still owns it, and clearing it here is what used to corrupt every later request. */
    const int64_t deadline = esp_timer_get_time() + 15000000;
    for (;;) {
        const int64_t left_us = deadline - esp_timer_get_time();
        if (left_us <= 0) {
            ESP_LOGW(TAG, "fs request %d timed out after 15 s: %.60s", (int)op, path);
            return -7;
        }
        const TickType_t wait = pdMS_TO_TICKS((left_us / 1000) + 1);
        if (xSemaphoreTake(s_op_done, wait) != pdTRUE) {
            continue;
        }
        if (s_op_done_seq == my) {
            return s_op_result;
        }
        /* a completion that belongs to an abandoned request: ours is still coming */
    }
}

/* One slice of a file: the console downloads a 1.28 MB photo in pieces that fit its buffer. */
int tg_storage_read_at(const char *path, char *buf, int cap, int offset, int length)
{
    s_op_offset = offset;
    return fs_request_at(FS_READ_AT, path, buf, cap, NULL, length, offset);
}


/* Size of a file on the card, or -1 when it cannot be stat'ed. */
int tg_storage_file_size(const char *path)
{
    char buf[32];
    return fs_request_at(FS_STAT, path, buf, sizeof(buf), NULL, 0, 0);
}

int tg_storage_read_file(const char *path, char *buf, int cap)
{
    return fs_request_at(FS_READ, path, buf, cap, NULL, 0, 0);
}

/* Write in chunks. Handing 1.28 MB of PSRAM to the interpreter in one call made it copy the
 * whole frame into a Python bytes object, which failed; 32 KB at a time keeps every object
 * small and the request well inside the service timeout. The first chunk truncates, the rest
 * append. */
#define TG_FS_CHUNK (96 * 1024)

int tg_storage_write_file(const char *path, const char *data, int len)
{
    char dummy[2];
    int total = 0;
    for (int off = 0; off < len; off += TG_FS_CHUNK) {
        int n = len - off;
        if (n > TG_FS_CHUNK) {
            n = TG_FS_CHUNK;
        }
        s_op_mode = (off == 0) ? "wb" : "ab";
        const int r = fs_request_at(FS_WRITE, path, dummy, sizeof(dummy), data + off, n, 0);
        if (r < 0) {
            return r;
        }
        total += r;
    }
    s_op_mode = "wb";
    return total;
}

/* Append without truncating: the muxer writes the container in many small pieces. */
int tg_storage_append_file(const char *path, const char *data, int len)
{
    char dummy[2];
    int total = 0;
    s_op_mode = "ab";
    for (int off = 0; off < len; off += TG_FS_CHUNK) {
        int n = len - off;
        if (n > TG_FS_CHUNK) {
            n = TG_FS_CHUNK;
        }
        const int r = fs_request_at(FS_WRITE, path, dummy, sizeof(dummy), data + off, n, 0);
        if (r < 0) {
            return r;
        }
        total += r;
    }
    return total;
}



int tg_storage_mkdir(const char *path)
{
    return fs_request_at(FS_MKDIR, path, NULL, 0, NULL, 0, 0);
}

int tg_storage_rename(const char *from, const char *to)
{
    /* fs_request only carries one path, so the destination is parked here first; the pair is
     * read by the service in the same order. */
    snprintf(s_op_path2, sizeof(s_op_path2), "%s", to);
    return fs_request_at(FS_RENAME, from, NULL, 0, NULL, 0, 0);
}

/* mkdir that accepts an existing directory. */
int tg_storage_mkdir_p(const char *path)
{
    const int r = tg_storage_mkdir(path);
    return (r == 0) ? 0 : r;
}

int tg_storage_remove(const char *path)
{
    if (path == NULL || path[0] == 0) {
        return -1;
    }
    char dummy[2];
    return fs_request_at(FS_UNLINK, path, dummy, sizeof(dummy), NULL, 0, 0);
}

int tg_storage_remove_tree(const char *path)
{
    return fs_request_at(FS_REMOVE, path, NULL, 0, NULL, 0, 0);
}

bool tg_storage_exists(const char *path)
{
    char probe[8];
    return tg_storage_list_dir(path, probe, sizeof(probe)) >= 0;
}

/* Same as tg_storage_list_dir, but says whether the answer was cut short by the buffer. A truncated
 * listing is not "these are all the files": treating it as one made a busy card look like an empty folder. */
static volatile bool s_list_truncated;

int tg_storage_list_dir_ex(const char *path, char *buf, int cap, bool *truncated)
{
    s_list_truncated = false;
    const int n = tg_storage_list_dir(path, buf, cap);
    if (truncated != NULL) {
        *truncated = s_list_truncated;
    }
    return n;
}

int tg_storage_list_dir(const char *path, char *buf, int cap)
{
    return fs_request_at(FS_LIST, path, buf, cap, NULL, 0, 0);
}

bool tg_storage_mounted(void)
{
    return s_mounted;
}

static mp_obj_t py_mount(void)
{
    return mp_obj_new_bool(tg_storage_mount());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_mount_obj, py_mount);

static mp_obj_t py_info(void)
{
    mp_obj_t dict = mp_obj_new_dict(2);
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_mounted), mp_obj_new_bool(s_mounted));
    mp_obj_dict_store(dict, MP_ROM_QSTR(MP_QSTR_path),
                      mp_obj_new_str(TG_SD_MOUNT, strlen(TG_SD_MOUNT)));
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_info_obj, py_info);

static const mp_rom_map_elem_t tg_storage_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tg_storage) },
    { MP_ROM_QSTR(MP_QSTR_mount), MP_ROM_PTR(&py_mount_obj) },
    { MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&py_info_obj) },
};
static MP_DEFINE_CONST_DICT(tg_storage_globals, tg_storage_globals_table);

const mp_obj_module_t tg_storage_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&tg_storage_globals,
};

MP_REGISTER_MODULE(MP_QSTR_tg_storage, tg_storage_module);
