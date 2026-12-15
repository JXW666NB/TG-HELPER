#ifndef MICROPY_HW_BOARD_NAME
#define MICROPY_HW_BOARD_NAME "TGOS S3 L2 lamp"
#endif
#define MICROPY_HW_MCU_NAME "ESP32-S3"

/* Flashed over a UART bridge, so the native-USB REPL is not needed and GPIO19/20 stay free for the panel. */
#define MICROPY_HW_ENABLE_UART_REPL (1)

#define MICROPY_PY_MACHINE_I2S (1)

/* GPIO19/GPIO20 are the USB Serial/JTAG pads on the ESP32-S3 and this board uses GPIO19 as the panel chip select.
 * The console is on UART0 (CH340) here, so the USB peripherals must stay off or they own those pads. */
#define MICROPY_HW_ESP_USB_SERIAL_JTAG (0)
#ifndef MICROPY_HW_ENABLE_USBDEV
#define MICROPY_HW_ENABLE_USBDEV (0)
#endif
