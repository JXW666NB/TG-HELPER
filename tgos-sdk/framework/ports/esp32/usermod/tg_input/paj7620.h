/*
 * PAJ7620U2 —— 探测 + 手势模式 + 手势解码
 *
 * 说明：完整手势识别依赖 PixArt 原厂的初始化寄存器序列（219 条），
 * 该序列取自 DFRobot 官方库（MIT），已与本地《PAJ7620U2 General Datasheet》
 * 的寄存器地图核对（Bank 选择 0xEF、PartID 0x00/0x01、手势标志 0x43/0x44）。
 * 实现在 paj7620_gesture.c。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t paj7620_probe(i2c_master_bus_handle_t bus, uint8_t addr, uint16_t *part_id);
bool      paj7620_present(void);
uint16_t  paj7620_part_id(void);
esp_err_t paj7620_read_flags(uint8_t *flag1, uint8_t *flag2);

/* 写入 219 条初始化寄存器，开启手势模式（game/normal 由寄存器 0x41/0x42 等决定） */
esp_err_t paj7620_gesture_init(i2c_master_bus_handle_t bus, uint8_t addr);

/* 把 0x43/0x44 的原始标志翻成名字；无手势返回 NULL */
const char *paj7620_gesture_name(uint8_t f1, uint8_t f2);

/* 调整检测距离：max_z 越大越远（0x18 默认，0x3C 约 20cm） */
esp_err_t paj7620_set_range(uint8_t max_z, uint8_t light_thd, uint8_t start_thd);

/* 读 0x54..0x5A AE 寄存器（最多 7 字节），用于估计手距离 */
esp_err_t paj7620_read_ae(uint8_t *buf, size_t len);

/* 读 0x6B S_State / 0x6C S_AvgY（平均亮度，可作手距离代理） */
esp_err_t paj7620_read_prox(uint8_t *state, uint8_t *avg_y);

/* 读目标中心坐标 0x3B..0x3E（12 位 X/Y，可反映手的运动轨迹） */
esp_err_t paj7620_read_cursor(uint16_t *x, uint16_t *y);
