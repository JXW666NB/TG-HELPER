/*
 * tg_lan - native Wi-Fi link for TGOS devices without a hosted co-processor.
 *
 * The glasses reach the network through the ESP32-C5 over SDIO (esp_hosted). The lamp and the gateway are plain
 * ESP32-S3 / ESP32 chips, so they use the on-chip Wi-Fi instead. This module owns:
 *
 *   - station bring-up from a tiny config file (first line SSID, second line password)
 *   - UDP discovery on 9999, compatible with TG Helper's lan_discovery.py (TGH-DISCOVER / TGOS-DISCOVER)
 *   - a minimal HTTP control surface: /id, /state, /cmd
 *
 * Part of TGOS (MicroPython usermod).
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start the station and the servers. Safe to call once, early in boot; it never blocks on the network. */
void tg_lan_start(void);

/* 0 = not configured, 1 = connecting, 2 = connected */
int tg_lan_status(void);

/* 电脑桥接地址与密钥（TGH 在 /bind 时下发或自动发现后写入）。 */
const char *tg_lan_pc_url(void);
const char *tg_lan_pc_key(void);

/* Current IPv4 address as a string, or "0.0.0.0". */
const char *tg_lan_ip(void);

#ifdef __cplusplus
}
#endif
