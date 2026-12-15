# Our own ESP32-C5 co-processor firmware

The board is an ESP32-P4-WIFI6-DB: the P4 runs TGOS, the C5 provides Wi-Fi 6 and Bluetooth 5 over SDIO. The C5
firmware is an ESP-Hosted **slave** image and is not touched when the P4 is flashed.

## The defect this firmware fixes

The shipped image answers Bluetooth scanning with an error raised inside the co-processor:

    ogf=0x08, ocf=0x000c, hci_err=0x207 : BLE_ERR_MEM_CAPACITY     (ogf/ocf = LE Set Scan Parameters)

HCI works there (the MAC reads back), MTU is 247, advertising starts, connections were never the problem - every
scan parameter shape was refused: 100 % duty, 50 %, 25 %, library defaults.

The cause is memory. Two measurements pin it down:

  * adding any reservation to the stock configuration stops the controller from starting at all:
        W tg_portal: hosted BT controller init failed (257), retrying      (257 = ESP_ERR_NO_MEM)
    so the co-processor's Bluetooth heap is already at its ceiling and has nothing to give;
  * taking allocations *away* makes the scanner work.

## What our image changes

Baseline: the slave project that ships inside the host component, so host and slave are one version
(esp-hosted 2.13.1 -> `PROJECT_VERSION` 2.13.1 in `slave/main/esp_hosted_coprocessor_fw_ver.h`).

| Setting | Value | Why |
|---|---|---|
| `CONFIG_BT_LE_SCAN_DUPL` | n | the duplicate-filter cache is allocated when a scan is created; without it the scan needs no cache |
| `CONFIG_BT_LE_RXBUF_OPT_ENABLED` | n | plain receive path instead of the optimisation |
| `CONFIG_BT_LE_EXT_ADV_RESERVED_MEMORY_COUNT` | 1 | was 2 - freed, not reserved |
| `CONFIG_BT_LE_CONN_RESERVED_MEMORY_COUNT` | 1 | was 2 |
| `CONFIG_ESP_HOSTED_CP_BT` | y | Bluetooth on the co-processor |
| `CONFIG_ESP_SDIO_HOST_INTERFACE` | y | SDIO to the P4 |
| `CONFIG_ESPTOOLPY_FLASHSIZE_4MB` | y | the shipped partition table does not fit in 2 MB |
| `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` | y | an image that never boots falls back to the previous slot |

Measured on the panel after flashing, with the same probe that used to fail:

    active: ok
    mac: 38:44:be:09:82:0e
    w100%: ok          <- LE Set Scan Parameters accepted
    w50%:  ok

Image: `network_adapter.bin`, 1,472,032 bytes, sha256
`336212e3a226405e640c293e29822277bb807fa5655fc17ca335f1acfc55b46d`.

## Build

    copy the component out of managed_components (the build writes into the tree)
    copy tools/c5fw/sdkconfig.defaults into <copy>/slave/sdkconfig.defaults
    idf.py -C <copy>/slave -B <builddir> set-target esp32c5
    idf.py -C <copy>/slave -B <builddir> build

Three traps, all of which cost time here:

  * `sdkconfig.defaults` is only read when the build directory has no `sdkconfig`. Delete the generated one after
    editing the defaults or nothing you wrote applies.
  * the shipped partition table needs 4 MB; without `CONFIG_ESPTOOLPY_FLASHSIZE_4MB` the build stops with
    "Partitions tables occupies 4.0MB of flash (4194304 bytes) which does not fit in configured flash size 2MB".
  * the C5's flash layout is small. Additions to the Bluetooth configuration do not fail the build, they fail at
    run time with init error 257.

## Flashing it

The C5 has no USB port of its own, so ESP-Hosted OTA over the same SDIO link is the only path in. `POST /c5ota` on
the console does it: the body is the raw image, it is received into PSRAM, and the OTA runs as a job so a
co-processor that stops answering cannot hold the HTTP server.

    python -c "…"   # POST <image> to http://<glasses>/c5ota?activate=1

Two limits learned the hard way:

  * **1400 bytes per RPC write.** With 32 KB chunks the co-processor stops answering
    (`rpc_core: Timeout waiting for Resp for [0x111](Req_OTAWrite)`), which looks exactly like "OTA is not
    supported". It is not: it is a payload budget of about 1.4 KB. At 1400 bytes a 1.47 MB image writes in ~42 s.
  * the upload path through the card is not usable for images this size - a multi-megabyte append goes through the
    interpreter's storage queue, which times out at 15 s and then wedges that queue.

`activate=1` switches the boot slot; afterwards the C5 restarts, the P4 loses the link for a few seconds, and a P4
reset brings everything back. Writing without `activate` leaves the running firmware untouched.

## Rolling back

The previous image is still in the other slot. Keeping a copy of it (`2.13.1`, raw app image, 1,288,320 bytes) lets
the same endpoint restore it. Waveshare's factory image (`firmware/ESP32-C5/esp32-c5-slave-260623.bin`, version
2.12.9) is a **merged** image for UART flashing at 0x0 and is not a valid OTA payload.

## If the co-processor ever stops answering OTA

The schematic gives the hardware answer:

| Net | Where it goes |
|---|---|
| `C5_CHIP_PU` (C5 reset) | P4 GPIO54, through R26 0R |
| `C5_BOOT`, `C5_U0TXD`, `C5_U0RXD`, GND | header/pads **H4** only |

The P4 can reset the co-processor but is not wired to its UART, so a USB-TTL adapter on H4 (3.3 V, cross TX/RX,
hold `C5_BOOT` low while resetting, P4 held in reset) is the last-resort path, at
`python -m esptool --chip esp32c5 -p COMx -b 460800 write-flash 0x0 <merged image>.bin`.
