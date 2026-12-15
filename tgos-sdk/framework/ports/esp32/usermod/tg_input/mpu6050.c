#include "mpu6050.h"

#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "mpu6050";

#define REG_SMPLRT_DIV   0x19
#define REG_CONFIG       0x1A
#define REG_GYRO_CONFIG  0x1B
#define REG_ACCEL_CONFIG 0x1C
#define REG_ACCEL_XOUT_H 0x3B
#define REG_PWR_MGMT_1   0x6B
#define REG_WHO_AM_I     0x75

#define ACCEL_LSB_PER_G  16384.0f   /* 卤2g  */
#define GYRO_LSB_PER_DPS 131.0f     /* 卤250 */

static i2c_master_dev_handle_t s_dev;
static bool s_present;

static esp_err_t wr(uint8_t reg, uint8_t val)
{
    if (!s_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
}

static esp_err_t rd(uint8_t reg, uint8_t *out, size_t len)
{
    if (!s_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, len, 100);
}

uint8_t mpu6050_who_am_i(void)
{
    uint8_t v = 0;
    if (rd(REG_WHO_AM_I, &v, 1) != ESP_OK) {
        return 0;
    }
    return v;
}

esp_err_t mpu6050_init(i2c_master_bus_handle_t bus, uint8_t addr)
{
    s_present = false;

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

    wr(REG_PWR_MGMT_1, 0x80);          /* 澶嶄綅 */
    vTaskDelay(pdMS_TO_TICKS(100));
    wr(REG_PWR_MGMT_1, 0x00);          /* 鍞ら啋锛屽唴閮?8MHz 鏃堕挓 */
    vTaskDelay(pdMS_TO_TICKS(10));
    wr(REG_SMPLRT_DIV, 0x07);          /* 1kHz/(1+7) = 125Hz */
    wr(REG_CONFIG, 0x04);              /* DLPF 21Hz，静态更稳 */
    wr(REG_GYRO_CONFIG, 0x00);         /* 卤250 dps */
    wr(REG_ACCEL_CONFIG, 0x00);        /* 卤2 g */

    uint8_t who = mpu6050_who_am_i();
    const char *model = "unknown";
    if (who == 0x68) {
        model = "MPU-6050";
    } else if (who == 0x70) {
        model = "MPU-6500(鍏煎)";
    } else if (who == 0x71) {
        model = "MPU-9250";
    } else if (who == 0x73) {
        model = "MPU-9255";
    } else if (who == 0x74) {
        model = "MPU-6515";
    }
    ESP_LOGI(TAG, "addr=0x%02X WHO_AM_I=0x%02X -> %s", addr, who, model);
    s_present = true;
    return ESP_OK;
}

bool mpu6050_present(void)
{
    return s_present;
}

esp_err_t mpu6050_read(mpu6050_data_t *out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "null");
    ESP_RETURN_ON_FALSE(s_present, ESP_ERR_INVALID_STATE, TAG, "not present");

    uint8_t b[14] = {0};
    ESP_RETURN_ON_ERROR(rd(REG_ACCEL_XOUT_H, b, sizeof(b)), TAG, "read");

    int16_t ax = (int16_t)((b[0] << 8) | b[1]);
    int16_t ay = (int16_t)((b[2] << 8) | b[3]);
    int16_t az = (int16_t)((b[4] << 8) | b[5]);
    /* b[6],b[7] = 娓╁害锛岀暐杩?*/
    int16_t gx = (int16_t)((b[8] << 8) | b[9]);
    int16_t gy = (int16_t)((b[10] << 8) | b[11]);
    int16_t gz = (int16_t)((b[12] << 8) | b[13]);

    out->ax = (float)ax / ACCEL_LSB_PER_G;
    out->ay = (float)ay / ACCEL_LSB_PER_G;
    out->az = (float)az / ACCEL_LSB_PER_G;
    out->gx = (float)gx / GYRO_LSB_PER_DPS;
    out->gy = (float)gy / GYRO_LSB_PER_DPS;
    out->gz = (float)gz / GYRO_LSB_PER_DPS;
    return ESP_OK;
}

/* 闈欐鍣０瀹炴祴锛氶噰鏍?200 娆★紝杈撳嚭姣忚酱鐨勫潎鍊煎拰鏍囧噯宸紙鍗曚綅 mg锛?*/
void mpu6050_noise_report(void)
{
    enum { N = 200 };
    double sum[3] = {0}, sq[3] = {0};
    int valid = 0;
    mpu6050_data_t d;

    for (int i = 0; i < N; i++) {
        if (mpu6050_read(&d) != ESP_OK) {
            return;
        }
        sum[0] += d.ax; sq[0] += (double)d.ax * d.ax;
        sum[1] += d.ay; sq[1] += (double)d.ay * d.ay;
        sum[2] += d.az; sq[2] += (double)d.az * d.az;
        valid++;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (valid == 0) {
        return;
    }
    const char *ax_name[3] = {"X", "Y", "Z"};
    for (int a = 0; a < 3; a++) {
        const double mean = sum[a] / valid;
        double var = sq[a] / valid - mean * mean;
        if (var < 0) {
            var = 0;
        }
        ESP_LOGI(TAG, "noise %s: mean=%+0.4f g  std=%0.4f g (%.1f mg)",
                 ax_name[a], mean, sqrt(var), sqrt(var) * 1000.0);
    }
}
