#ifndef TG_STORAGE_H
#define TG_STORAGE_H

#include <stdbool.h>

bool tg_storage_mount(void);
bool tg_storage_mounted(void);
/* Mount diagnostics: attempts, last failure flag, current state. */
void tg_storage_mount_info(int *tries, int *err, bool *mounted);
/* What file system the card carries (diagnosis: VfsFat only reads FAT12/16/32). */
void tg_storage_fs_info(char *kind, int cap, bool *probed);
/* DESTRUCTIVE: format the card as FAT and mount it. Only on an explicit request. */
bool tg_storage_format(void);
/* DESTRUCTIVE: format the card and erase the stored pairing, then reboot. */
void tg_factory_reset(void);
/* Boot-time: erase stored settings if a factory reset was requested. Call before nvs_flash_init(). */
bool tg_factory_erase_nvs_if_pending(void);
bool tg_storage_factory_pending(void);
/* True when no card was found on this boot (no-card mode). */
bool tg_storage_no_card(void);
void tg_storage_factory_consume(void);
void tg_storage_mount_schedule(void);


/* Service pending file requests. Called on the interpreter task only. */
void tg_storage_service(void);

/* File access from any task (the work happens on the interpreter task). */
int tg_storage_read_at(const char *path, char *buf, int cap, int offset, int length);

int tg_storage_append_file(const char *path, const char *data, int len);

int tg_storage_read_file(const char *path, char *buf, int cap);
int tg_storage_write_file(const char *path, const char *data, int len);
int tg_storage_list_dir(const char *path, char *buf, int cap);
/* Listing that also reports truncation (a busy card is not an empty folder). */
int tg_storage_list_dir_ex(const char *path, char *buf, int cap, bool *truncated);
/* Directories and removal, used by the package installer. */
/* Ask the interpreter task to rescan /sd/apps (an install finished). */
void tg_storage_scan_request(void);

/* Bring an older card layout into the current one; call once after the mount. */
void tg_storage_migrate_layout(void);
int tg_storage_file_size(const char *path);
int tg_storage_mkdir(const char *path);
int tg_storage_rename(const char *from, const char *to);
int tg_storage_remove_tree(const char *path);
/* Delete one file. */
int tg_storage_remove(const char *path);
bool tg_storage_exists(const char *path);

#endif
