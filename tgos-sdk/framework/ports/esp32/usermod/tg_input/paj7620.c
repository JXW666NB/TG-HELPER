#include "paj7620.h"

#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "paj7620";

#define REG_BANK_SEL   0xEF
#define REG_PART_ID    0x00
#define REG_INT_FLAG1  0x43
#define REG_INT_FLAG2  0x44

static i2c_master_dev_handle_t s_dev;
static bool s_present;
static uint16_t s_part_id;

static esp_err_t wr(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
}

static esp_err_t rd(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, len, 100);
}

esp_err_t paj7620_probe(i2c_master_bus_handle_t bus, uint8_t addr, uint16_t *part_id)
{
    s_present = false;
    s_part_id = 0;

    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &cfg, &s_dev), TAG, "add_device");

    if (i2c_master_probe(bus, addr, 50) != ESP_OK) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return ESP_ERR_NOT_FOUND;
    }

    /* 选 Bank0 后读 Part_ID（2 字节，大端，期望 0x7620） */
    uint8_t b[2] = {0};
    esp_err_t err = wr(REG_BANK_SEL, 0x00);
    if (err == ESP_OK) {
        err = rd(REG_PART_ID, b, 2);
    }
    if (err != ESP_OK) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return err;
    }

    /* Part_ID 是低字节在前（实测 0x20,0x76 -> 0x7620） */
    s_part_id = (uint16_t)((b[1] << 8) | b[0]);
    s_present = true;
    if (part_id) {
        *part_id = s_part_id;
    }
    ESP_LOGI(TAG, "addr=0x%02X Part_ID=0x%04X", addr, s_part_id);
    return ESP_OK;
}

bool paj7620_present(void)
{
    return s_present;
}

uint16_t paj7620_part_id(void)
{
    return s_part_id;
}

esp_err_t paj7620_read_flags(uint8_t *flag1, uint8_t *flag2)
{
    ESP_RETURN_ON_FALSE(s_present, ESP_ERR_INVALID_STATE, TAG, "not present");
    uint8_t b[2] = {0};
    ESP_RETURN_ON_ERROR(rd(REG_INT_FLAG1, b, 2), TAG, "read flags");
    if (flag1) {
        *flag1 = b[0];
    }
    if (flag2) {
        *flag2 = b[1];
    }
    return ESP_OK;
}

/* 读取 AE / AG 相关只读寄存器（0x54..0x5A，datasheet 5.4 节）
 * 用于估计"手离传感器多远"：手越近 -> 反射越强 -> AE 压低曝光/增益
 */
esp_err_t paj7620_read_ae(uint8_t *buf, size_t len)
{
    ESP_RETURN_ON_FALSE(s_present, ESP_ERR_INVALID_STATE, TAG, "not present");
    ESP_RETURN_ON_FALSE(buf != NULL && len <= 7, ESP_ERR_INVALID_ARG, TAG, "bad arg");
    uint8_t reg = 0x54;
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, 100);
}

/* 读接近状态：0x6B S_State（状态），0x6C S_AvgY（图像平均亮度，可作距离代理） */
esp_err_t paj7620_read_prox(uint8_t *state, uint8_t *avg_y)
{
    ESP_RETURN_ON_FALSE(s_present, ESP_ERR_INVALID_STATE, TAG, "not present");
    uint8_t reg = 0x6B;
    uint8_t b[2] = {0};
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_dev, &reg, 1, b, 2, 100), TAG, "read prox");
    if (state) {
        *state = b[0];
    }
    if (avg_y) {
        *avg_y = b[1];
    }
    return ESP_OK;
}

/* 读目标中心坐标：0x3B/3C = X[11:0]，0x3D/3E = Y[11:0]（datasheet 5.8，只读） */
esp_err_t paj7620_read_cursor(uint16_t *x, uint16_t *y)
{
    ESP_RETURN_ON_FALSE(s_present, ESP_ERR_INVALID_STATE, TAG, "not present");
    uint8_t reg = 0x3B;
    uint8_t b[4] = {0};
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_dev, &reg, 1, b, 4, 100), TAG, "read cursor");
    if (x) {
        *x = (uint16_t)(((b[1] & 0x0F) << 8) | b[0]);
    }
    if (y) {
        *y = (uint16_t)(((b[3] & 0x0F) << 8) | b[2]);
    }
    return ESP_OK;
}
