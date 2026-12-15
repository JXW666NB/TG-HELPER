/* SSD1306 128x64 over I2C for the TGOS N1 gateway. */
#include <string.h>

#include "esp_log.h"
#include "driver/i2c.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ssd1306.h"
#include "tg_font5x7.h"

static const char *TAG = "ssd1306";

#define N1_I2C_PORT I2C_NUM_0
#define N1_I2C_FREQ 400000

static uint8_t s_addr;
static bool s_ready;
static uint8_t s_buf[8][128];   /* 8 pages x 128 columns */

static esp_err_t wr(uint8_t ctrl, const uint8_t *data, size_t len)
{
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (uint8_t)(s_addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write_byte(cmd, ctrl, true);
    if (len) {
        i2c_master_write(cmd, (uint8_t *)data, len, true);
    }
    i2c_master_stop(cmd);
    esp_err_t err = i2c_master_cmd_begin(N1_I2C_PORT, cmd, pdMS_TO_TICKS(50));
    i2c_cmd_link_delete(cmd);
    return err;
}

static esp_err_t cmd(uint8_t c)
{
    return wr(0x00, &c, 1);
}

bool ssd1306_init(int sda_gpio, int scl_gpio, int i2c_addr)
{
    s_addr = (uint8_t)i2c_addr;
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = sda_gpio,
        .scl_io_num = scl_gpio,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = N1_I2C_FREQ,
    };
    if (i2c_param_config(N1_I2C_PORT, &conf) != ESP_OK) {
        ESP_LOGE(TAG, "i2c param failed");
        return false;
    }
    if (i2c_driver_install(N1_I2C_PORT, I2C_MODE_MASTER, 0, 0, 0) != ESP_OK) {
        ESP_LOGE(TAG, "i2c driver install failed");
        return false;
    }
    /* Standard 128x64 init from the SSD1306 datasheet application note. */
    static const uint8_t init_seq[] = {
        0xAE, 0x20, 0x00, 0xB0, 0xC8, 0x00, 0x10, 0x40, 0x81, 0xCF, 0xA1, 0xA6, 0xA8, 0x3F,
        0xA4, 0xD3, 0x00, 0xD5, 0x80, 0xD9, 0xF1, 0xDA, 0x12, 0xDB, 0x40, 0x8D, 0x14, 0xAF,
    };
    for (size_t i = 0; i < sizeof(init_seq); i++) {
        if (cmd(init_seq[i]) != ESP_OK) {
            ESP_LOGE(TAG, "panel does not answer at 0x%02X (check SDA/SCL/power)", i2c_addr);
            return false;
        }
    }
    s_ready = true;
    memset(s_buf, 0, sizeof(s_buf));
    ssd1306_flush();
    ESP_LOGI(TAG, "panel ready (SDA %d, SCL %d, addr 0x%02X)", sda_gpio, scl_gpio, i2c_addr);
    return true;
}

void ssd1306_clear(void)
{
    memset(s_buf, 0, sizeof(s_buf));
}

void ssd1306_text(int line, const char *text)
{
    if (!s_ready || line < 0 || line >= 8 || text == NULL) {
        return;
    }
    uint8_t *row = s_buf[line];
    memset(row, 0, 128);
    int x = 0;
    for (const char *p = text; *p && x + 6 <= 128; p++) {
        unsigned ch = (unsigned char)*p;
        if (ch < FONT5X7_FIRST || ch > FONT5X7_LAST) {
            ch = '?';
        }
        const uint8_t *glyph = k_font5x7[ch - FONT5X7_FIRST];
        for (int gy = 0; gy < 7; gy++) {
            for (int gx = 0; gx < 5; gx++) {
                if ((glyph[gy] >> (4 - gx)) & 1) {
                    row[x + gx] |= (uint8_t)(1 << gy);
                }
            }
        }
        x += 6;
    }
}

void ssd1306_flush_raw(const uint8_t buf[8][128])
{
    if (!s_ready || buf == NULL) {
        return;
    }
    for (int page = 0; page < 8; page++) {
        cmd((uint8_t)(0xB0 | page));
        cmd(0x00);
        cmd(0x10);
        wr(0x40, (const uint8_t *)buf[page], 128);
    }
}

void ssd1306_flush(void)
{
    ssd1306_flush_raw((const uint8_t (*)[128])s_buf);
}
