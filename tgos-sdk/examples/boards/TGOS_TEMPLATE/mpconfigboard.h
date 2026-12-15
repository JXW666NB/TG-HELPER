#ifndef MICROPY_HW_BOARD_NAME
#define MICROPY_HW_BOARD_NAME "TGOS <NAME>"
#endif
#define MICROPY_HW_MCU_NAME "ESP32-S3"   /* 或 ESP32-P4 */

/* 串口 REPL：从 UART 桥刷机/看日志时打开；用原生 USB 时按芯片调整 */
#define MICROPY_HW_ENABLE_UART_REPL (1)
#define MICROPY_PY_MACHINE_I2S (1)

/* S3 原生 USB 与面板引脚冲突时关掉 USB Serial/JTAG（参考 TGOS_S3_L2）：
#define MICROPY_HW_ESP_USB_SERIAL_JTAG (0)
#define MICROPY_HW_ENABLE_USBDEV (0)
*/

/* P4 板常关 WiFi/BT（由外部协处理器/变体提供）：
#define MICROPY_PY_NETWORK_WLAN (0)
#define MICROPY_PY_BLUETOOTH (0)
*/
