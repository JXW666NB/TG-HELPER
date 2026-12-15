#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Start the system BLE service: NimBLE host, the FFE0 service and advertising.
 * Returns true when the host was started; actual advertising begins once the host synchronises. */
bool tg_ble_start(void);
bool tg_ble_running(void);
void tg_ble_stats(uint32_t *rx_count, uint32_t *rx_bytes, const char **last);
