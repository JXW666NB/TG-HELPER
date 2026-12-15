#ifndef TG_SDCARD_H
#define TG_SDCARD_H

#include <stdbool.h>
#include <stdint.h>

#include "py/obj.h"

/* 唯一的 TF 卡管理者：独占 sdmmc 主机，负责 LDO 供电与上电时序，并向上提供一个块设备对象。 */

bool tg_sd_init(void);
bool tg_sd_ready(void);
int tg_sd_capacity_mb(void);
int tg_sd_read(int64_t lba, void *dst, int count);
int tg_sd_write(int64_t lba, const void *src, int count);

/* MicroPython 块设备对象（readblocks/writeblocks/ioctl），供 VfsFat 挂载使用。 */
mp_obj_t tg_sd_blockdev(void);

#endif
