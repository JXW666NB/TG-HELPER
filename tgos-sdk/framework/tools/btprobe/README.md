# btprobe - what can the Bluetooth controller actually do

The scan fails with `OSError(-519)` and the stack log explains it:

    I NimBLE: ogf=0x08, ocf=0x000c, hci_err=0x207 : BLE_ERR_MEM_CAPACITY (Memory Capacity Exceeded)

`ogf=0x08 ocf=0x000c` is **LE Set Scan Parameters** and 0x207 is the controller refusing it for lack of memory. This
application asks the controller four separate questions and shows the answers on the panel, so the failure can be
localised instead of guessed at.

Measured on ESP32-P4 + ESP32-C5 (hosted):

    active: ok                 host stack starts
    mac: 38:44:be:09:82:0e     HCI carries commands and events
    mtu: 247                   connection memory is fine
    adv: ok                    advertising works (a different memory pool)
    scan1000/scan5000: -519    scanning specifically is refused

Scan parameters were swept as well - 100 % duty (window == interval), 50 %, 25 %, and the library defaults - and
every shape is refused, so it is not the parameters.

Ruled out by control runs:

  * `CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM` (transport buffers in PSRAM), the only Bluetooth-related config
    difference from the commit where scanning last worked: rebuilt with it disabled, same -519;
  * a stale scan left inside the co-processor: the board already hard-resets the C5 on every host boot
    (`CONFIG_ESP_HOSTED_SLAVE_RESET_ON_EVERY_HOST_BOOTUP=y`), and cancelling the scan first changes nothing;
  * the same controller also refuses after a disable/enable cycle.

What is left is the co-processor's own Bluetooth stack: it accepts advertising but has no memory to give a scan
context. That is inside the C5 firmware, not something the host can configure.

The lease half of this works and was measured while the scan failed: `ble -> "app", refs 1` while the application
holds the radio, `ble -> "-", refs 0` afterwards, released through `try/finally` on every path.
