# btscan v0.7 - diagnose the scan call itself.
#
# OSError(-519) is BLE_HS_EBUSY from gap_scan: the host answered "busy", usually because it has not finished
# syncing with the controller yet or an earlier procedure is still running. Each step is logged so the failure
# says which one it is, and the radio is given a moment to sync before the scan starts.

import time
import tg_display as d
import tg_dev

LABEL = "蓝牙扫描"
_OWNER = "app"
_lines = []
_seen = {}


def _log(msg):
    _lines.append(str(msg))


def _scan():
    del _lines[:]
    _seen.clear()
    if tg_dev.acquire("ble", _OWNER) != 0:
        _log("radio: busy")
        return
    ble = None
    try:
        import bluetooth
        ble = bluetooth.BLE()
        _log("ble: created")
        try:
            ble.active(True)
            _log("ble: active")
        except Exception as e:
            _log("active: %s" % repr(e)[:18])
            return
        # Let the host sync with the controller before asking for a procedure; EBUSY here means "not ready yet".
        time.sleep_ms(800)

        def irq(event, data):
            if event == 5:
                addr_type, addr, adv_type, rssi, adv_data = data
                key = bytes(addr)
                if key not in _seen:
                    _seen[key] = rssi

        ble.irq(irq)
        started = False
        for attempt in range(3):
            try:
                ble.gap_scan(5000, 30000, 30000)
                started = True
                break
            except Exception as e:
                _log("try%d: %s" % (attempt + 1, repr(e)[:16]))
                try:
                    ble.gap_scan(None)
                except Exception:
                    pass
                time.sleep_ms(600)
        if not started:
            return
        t0 = time.time()
        while time.time() - t0 < 7:
            time.sleep_ms(200)
            if len(_seen) >= 12:
                break
        _log("devices: %d" % len(_seen))
        rssis = sorted(_seen.values(), reverse=True)[:3]
        if rssis:
            _log("top rssi: %s" % ", ".join(str(r) for r in rssis))
    finally:
        if ble is not None:
            for step in (lambda: ble.gap_scan(None), lambda: ble.irq(None), lambda: ble.active(False)):
                try:
                    step()
                except Exception:
                    pass
        tg_dev.release("ble", _OWNER)


def _draw():
    d.clear(0x0000)
    d.text(4, 2, "蓝牙扫描 v7", 0x07E0, 1)
    y = 15
    for l in _lines[:8]:
        d.text(4, y, l[:27], 0xFFFF)
        y += 8
    d.flush()


def start():
    _scan()
    _draw()


def tick():
    pass


def event(name):
    if name == "back":
        return True
    if name in ("forward", "up"):
        _scan()
        _draw()
    return False
