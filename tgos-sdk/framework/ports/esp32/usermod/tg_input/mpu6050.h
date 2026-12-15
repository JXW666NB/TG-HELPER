/* MPU-6050 最小驱动（仅加速度 + 陀螺仪原始读数） */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

typedef struct {
    float ax, ay, az;   /* 单位 g */
    float gx, gy, gz;   /* 单位 deg/s */
} mpu6050_data_t;

esp_err_t mpu6050_init(i2c_master_bus_handle_t bus, uint8_t addr);  /* addr: 0x68 或 0x69 */
bool      mpu6050_present(void);
esp_err_t mpu6050_read(mpu6050_data_t *out);
uint8_t   mpu6050_who_am_i(void);   /* 期望 0x68 */

void mpu6050_noise_report(void);
