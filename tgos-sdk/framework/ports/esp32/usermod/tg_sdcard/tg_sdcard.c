/* 唯一的 TF 卡管理者：硬件初始化、供电、以及给 MicroPython 的块设备对象。
 *
 * 为什么要有它：MicroPython 的 machine.SDCard 在 ESP32-P4 上不接 LDO 通道 4，也不做我们需要的上电时序，
 * 结果"识别得到、写就失败"（0x109 INVALID_CRC / EIO）。同一块板、同一张卡，用 IDF 直驱（本文件的做法）
 * 5/5 位置读写校验全部通过。
 *
 * 分工：
 *   - 本模块独占 sdmmc 主机与卡，负责上电、识别；
 *   - 通过 register 出来的块设备对象，MicroPython 的 VfsFat 仍能正常挂载与读写文件；
 *   - 上层（tg_storage）只调用 tg_sd_init() / tg_sd_blockdev()。
 */

#include <string.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_ldo_regulator.h"

#include "py/runtime.h"
#include "py/obj.h"
#include "extmod/vfs.h"

#include "tg_sdcard.h"

static const char *TAG = "tg_sdcard";

#define SD_CLK   43
#define SD_CMD   44
#define SD_D0    39
#define SD_D1    40
#define SD_D2    41
#define SD_D3    42
#define SD_PWR   45
#define SD_LDO   4

static sdmmc_card_t s_card;
static bool s_card_ready;
static bool s_host_up;
static esp_ldo_channel_handle_t s_ldo;

static void power_cycle(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << SD_PWR,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(SD_PWR, 1);          /* active low: off */
    vTaskDelay(pdMS_TO_TICKS(120));
    gpio_set_level(SD_PWR, 0);          /* on */
    vTaskDelay(pdMS_TO_TICKS(250));
}

bool tg_sd_init(void)
{
    if (s_card_ready) {
        return true;
    }
    if (s_ldo == NULL) {
        esp_ldo_channel_config_t cfg = { .chan_id = SD_LDO, .voltage_mv = 3300 };
        const esp_err_t e = esp_ldo_acquire_channel(&cfg, &s_ldo);
        ESP_LOGW(TAG, "SDMMC IO rail (LDO ch%d 3.3V): %s", SD_LDO, esp_err_to_name(e));
        if (e != ESP_OK) {
            return false;
        }
    }
    power_cycle();

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    /* SLOT 0, not 1: on this board the ESP32-C5 co-processor links over SDIO on host slot 1. A standalone
     * self-test without the radio worked on slot 1, but inside the system that slot belongs to the radio and
     * taking it made WLAN fail card-init every two seconds. */
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;     /* 40 MHz after identification */
    host.flags |= SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = SD_CLK;
    slot.cmd = SD_CMD;
    slot.d0 = SD_D0;
    slot.d1 = SD_D1;
    slot.d2 = SD_D2;
    slot.d3 = SD_D3;

    esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "host init: %s", esp_err_to_name(err));
        return false;
    }
    s_host_up = true;
    err = sdmmc_host_init_slot(SDMMC_HOST_SLOT_0, &slot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slot init: %s", esp_err_to_name(err));
        return false;
    }
    memset(&s_card, 0, sizeof(s_card));
    err = sdmmc_card_init(&host, &s_card);
    if (err != ESP_OK) {
        /* No sdmmc_host_deinit() here: tearing the host down on this path corrupted the shared internal DMA
         * heap (the display's SPI then failed every TX buffer allocation and the board panicked). Instead the
         * attempt is made once per boot - see s_init_tried - so nothing leaks and nothing is torn down. */
        ESP_LOGE(TAG, "card init: %s", esp_err_to_name(err));
        return false;
    }
    s_card_ready = true;
    ESP_LOGI(TAG, "card '%.8s' %d MB, 4-bit, %d kHz", s_card.cid.name,
             (int)(((unsigned long long)s_card.csd.capacity * s_card.csd.sector_size) / (1024 * 1024)),
             s_card.real_freq_khz);
    return true;
}

bool tg_sd_ready(void)
{
    return s_card_ready;
}

int tg_sd_capacity_mb(void)
{
    if (!s_card_ready) {
        return 0;
    }
    return (int)(((unsigned long long)s_card.csd.capacity * s_card.csd.sector_size) / (1024 * 1024));
}

int tg_sd_read(int64_t lba, void *dst, int count)
{
    if (!s_card_ready) {
        return -1;
    }
    const esp_err_t e = sdmmc_read_sectors(&s_card, dst, (size_t)lba, (size_t)count);
    return (e == ESP_OK) ? 0 : (int)e;
}

int tg_sd_write(int64_t lba, const void *src, int count)
{
    if (!s_card_ready) {
        return -1;
    }
    const esp_err_t e = sdmmc_write_sectors(&s_card, src, (size_t)lba, (size_t)count);
    return (e == ESP_OK) ? 0 : (int)e;
}

/* ------------------------------------------------------------------ MicroPython 块设备 */

extern const mp_obj_type_t tg_sd_bdev_type;

typedef struct {
    mp_obj_base_t base;
} tg_sd_bdev_t;

const mp_obj_type_t tg_sd_bdev_type;
static const tg_sd_bdev_t s_bdev = { { &tg_sd_bdev_type } };

static void bdev_check(int rc)
{
    if (rc != 0) {
        mp_raise_OSError(5);            /* EIO */
    }
}

static mp_obj_t bdev_readblocks(mp_obj_t self, mp_obj_t block_num, mp_obj_t buf)
{
    (void)self;
    mp_buffer_info_t bi;
    mp_get_buffer_raise(buf, &bi, MP_BUFFER_WRITE);
    const int blocks = bi.len / 512;
    bdev_check(tg_sd_read((int64_t)mp_obj_get_int(block_num), bi.buf, blocks));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(bdev_readblocks_obj, bdev_readblocks);

static mp_obj_t bdev_writeblocks(mp_obj_t self, mp_obj_t block_num, mp_obj_t buf)
{
    (void)self;
    mp_buffer_info_t bi;
    mp_get_buffer_raise(buf, &bi, MP_BUFFER_READ);
    const int blocks = bi.len / 512;
    bdev_check(tg_sd_write((int64_t)mp_obj_get_int(block_num), bi.buf, blocks));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(bdev_writeblocks_obj, bdev_writeblocks);

static mp_obj_t bdev_ioctl(mp_obj_t self, mp_obj_t cmd, mp_obj_t arg)
{
    (void)self;
    (void)arg;
    switch (mp_obj_get_int(cmd)) {
        case MP_BLOCKDEV_IOCTL_INIT:
        case MP_BLOCKDEV_IOCTL_DEINIT:
        case MP_BLOCKDEV_IOCTL_SYNC:
            return MP_OBJ_NEW_SMALL_INT(0);
        case MP_BLOCKDEV_IOCTL_BLOCK_COUNT:
            return MP_OBJ_NEW_SMALL_INT(s_card_ready ? (mp_int_t)s_card.csd.capacity : 0);
        case MP_BLOCKDEV_IOCTL_BLOCK_SIZE:
            return MP_OBJ_NEW_SMALL_INT(512);
        default:
            return MP_OBJ_NEW_SMALL_INT(-1);
    }
}
static MP_DEFINE_CONST_FUN_OBJ_3(bdev_ioctl_obj, bdev_ioctl);

static const mp_rom_map_elem_t bdev_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_readblocks), MP_ROM_PTR(&bdev_readblocks_obj) },
    { MP_ROM_QSTR(MP_QSTR_writeblocks), MP_ROM_PTR(&bdev_writeblocks_obj) },
    { MP_ROM_QSTR(MP_QSTR_ioctl), MP_ROM_PTR(&bdev_ioctl_obj) },
};
static MP_DEFINE_CONST_DICT(bdev_locals, bdev_locals_table);

MP_DEFINE_CONST_OBJ_TYPE(
    tg_sd_bdev_type,
    MP_QSTR_TGSdCard,
    MP_TYPE_FLAG_NONE,
    locals_dict, &bdev_locals
);

mp_obj_t tg_sd_blockdev(void)
{
    return MP_OBJ_FROM_PTR(&s_bdev);
}
