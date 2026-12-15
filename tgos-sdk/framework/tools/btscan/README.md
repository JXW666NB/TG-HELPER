# btscan - prove the Bluetooth radio works

`bluetooth.BLE().active(True)` only says the host came up. This application activates the radio and scans for six
seconds, so the result exercises the whole path: NimBLE host -> virtual HCI -> the C5 co-processor -> radio.

Measured on the board:

    radio: on
    devices: 4
    top rssi: -65, -74, -84

The board has no radio of its own. What made this work, in order:

  * `esp_hosted_connect_to_slave()` and `esp_hosted_bt_controller_init/enable()` are called **after** the station
    joins - the SDIO link is not up at one second and the init returns -1 there;
  * the NimBLE buffer pool is sized for one connection instead of four, because `esp_nimble_init()` allocates it
    from internal RAM and this firmware has about 34 KB free at that moment (`BLE_INIT: nimble host init failed`
    before the change);
  * `CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE=y` and `CONFIG_ESP_HOSTED_NIMBLE_HCI_VHCI=y` with the controller disabled,
    which the board defaults already carried.

Install it over HTTP (`/install` with a package built by tools/netprobe/pack_tgp.py) and open it from the menu.

## Tear the radio down before returning

The first version left the scan running with its IRQ handler installed. The device then stopped answering file
requests (15 s timeouts) and stopped logging altogether - only a reset recovered it, because the interpreter never
became idle again once Bluetooth owned its event path.

The application now stops the scan, drops the handler and deactivates the radio before it returns:

    ble.gap_scan(None); ble.irq(None); ble.active(False)

After that the console keeps working once the application is left: /ls answered in 2.4 s (the first request still
waits behind the interpreter) and /cat in 0.19 s.

## Open defect: gap_scan answers EBUSY

Current build, every step logged on the panel:

    ble: created
    ble: active
    try1: OSError(-519,)
    try2: OSError(-519,)
    try3: OSError(-519,)

`active(True)` succeeds; `gap_scan` answers -519 (BLE_HS_EBUSY) three times in a row, with an 800 ms wait after
activation and 600 ms between attempts. EBUSY from gap_scan means the host has not finished syncing with the
controller, so the HCI path over VHCI is not carrying the reset/command flow - the radio never reaches "ready to
scan" even though the controller reports enabled.

Measured earlier the same day, before the last round of changes: "radio: on / devices: 4 / top rssi: -65, -74,
-84". So the radio path does work; something since then broke the sync. Ruled out as the cause: the
`CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM` setting (disabled for a control run, same -519) and the
acquire/release of "ble" at bring-up (commented out for a control run, same -519).

Next: log the NimBLE host sync callback and the VHCI command flow, or compare the BT bring-up ordering against
the day it worked.
