/*
 * tg_input - C-level input API used by tg_shell.
 */
#pragma once

#include <stdbool.h>
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Non-NULL gesture name ("left", "right", "up", "down", "forward",
 * "backward") when a new gesture is pending, otherwise NULL. */
const char *tg_input_poll(void);

/* Non-raising bring-up (safe from a FreeRTOS task). */
bool tg_input_open(void);

/* Switch between hand gestures (false) and head movement (true). */
/* The I2C master bus the sensors sit on (used by the recorder). */
void *tg_input_bus(void);

bool tg_input_set_mode(bool imu);
bool tg_input_imu_mode(void);

/* True once the selected sensor answered on I2C. */
bool tg_input_ready(void);

#ifdef __cplusplus
}
#endif

i2c_master_bus_handle_t tg_input_i2c_bus(void);
