# findphone - anti-lost by RSSI proximity (Bluetooth 5.3 part; no Channel Sounding, no antenna array).
#
# Hard rule learnt here: the interrupt handler must not allocate strings. MicroPython allows only a few blocks there
# and a failure is silent - the scan simply delivers nothing, which looks exactly like "the radio is not scanning".
# So the handler stores the raw address bytes and a timestamp, and every string is built on the drawing side.

import bluetooth
import time

try:
    import tg_bt
except Exception:
    tg_bt = None

try:
    import tg_display as d
except Exception:
    d = None

TARGET_PATH = "/sd/AppData/findphone/target.txt"
REPORT_PATH = "/sd/AppData/findphone/fp.txt"
THRESHOLD = -80
SEEN_TIMEOUT_MS = 8000
RELOCK_MS = 30000     # the target left for good: lock onto whatever is strongest now
SCAN_MS = 3000

_ble = None
_target = None
_target_bytes = None
_seen = {}
_best = None
_total = 0
_err = ""
_scan_state = "idle"
_report_pending = False


def _hex(a):
    return ":".join("%02X" % b for b in a)


def _load_target():
    global _target, _target_bytes
    try:
        with open(TARGET_PATH) as f:
            t = f.read().strip()
        if t:
            _target = t
            parts = t.split(":")
            if len(parts) == 6:
                _target_bytes = bytes(int(x, 16) for x in parts)
            return
    except Exception:
        pass
    _target = None
    _target_bytes = None


def _save_target(a):
    global _target, _target_bytes
    _target = _hex(a)
    _target_bytes = a
    try:
        try:
            os.mkdir("/sd/AppData/findphone")
        except Exception:
            pass
        with open(TARGET_PATH, "w") as f:
            f.write(_target)
    except Exception:
        pass


import os


def _irq(event, data):
    global _total, _best, _err, _scan_state
    try:
        if event == 5:                       # scan result: (addr_type, addr, adv_type, rssi, adv_data)
            a = bytes(data[1])   # the stack hands over a bytearray, which cannot be a dictionary key
            r = data[3]
            _total += 1
            _seen[a] = (time.ticks_ms(), r)
            if _best is None or r > _best[1]:
                _best = (a, r)
            if _target_bytes is None and r > -60:
                _save_target(a)
        elif event == 6:                     # scan done: keep scanning
            global _report_pending
            _report_pending = True
            _scan_state = "done"
            if _ble is not None:
                _ble.gap_scan(SCAN_MS, 30000, 15000, True)
                _scan_state = "scanning"
    except Exception as e:
        _err = repr(e)[:38]


def start():
    global _ble, _scan_state, _err
    _load_target()
    # Bring the controller up first. MicroPython's bluetooth module never calls esp_hosted_bt_controller_init/enable,
    # and every scenario that worked earlier did so on a stack some other component had already initialised. Without
    # this, gap_scan on a fresh boot simply delivers nothing.
    if tg_bt is not None:
        try:
            tg_bt.init()
            _err = "bt-init ok"
        except Exception as e:
            _err = "bt-init " + type(e).__name__
    try:
        _ble = bluetooth.BLE()
        _ble.active(True)
        _ble.irq(_irq)
        _ble.gap_scan(SCAN_MS, 30000, 15000, True)
        _scan_state = "scanning"
    except Exception as e:
        _err = repr(e)[:38]
        _scan_state = "start failed"
        _ble = None


def _status():
    global _scan_state
    now = time.ticks_ms()
    if _target_bytes is None:
        return ("no target yet", 0xFFFF, None)
    v = _seen.get(_target_bytes)
    if v is None or time.ticks_diff(now, v[0]) > SEEN_TIMEOUT_MS:
        return ("LEFT BEHIND", 0xF800, None)
    r = v[1]
    if r < THRESHOLD:
        return ("LEFT BEHIND", 0xF800, r)
    return ("with you", 0x07E0, r)


def _draw():
    if d is None:
        return
    d.clear(0x0000)
    d.text(4, 2, "FIND PHONE", 0x07E0, 1)
    d.text(4, 14, ("tgt " + (_target or "(auto)"))[:26], 0xFFFF, 1)
    d.text(4, 26, ("%s  n=%d  dev=%d" % (_scan_state, _total, len(_seen)))[:26], 0x8C71, 1)
    st, color, rssi = _status()
    d.text(4, 40, st[:26], color, 1)
    if rssi is not None:
        d.text(4, 54, ("%d dBm  thr %d" % (rssi, THRESHOLD))[:26], 0xC618, 1)
    elif _err:
        d.text(4, 54, _err[:26], 0xF800, 1)
    d.flush()


def _maybe_relock():
    """A recorded target that has been gone for a long time is useless - the wearer is in a different place.
    Re-lock onto the strongest device currently in range, so the application stays useful without a console."""
    global _target, _target_bytes, _best
    if _best is None or _target_bytes is None:
        return
    rec = _seen.get(_target_bytes)
    if rec is not None:
        return
    if _best[1] > -75:
        _save_target(_best[0])
        _target = _hex(_best[0])
        _target_bytes = bytes(_best[0])


def tick():
    global _report_pending
    _maybe_relock()
    if _report_pending:
        _report_pending = False
        try:
            with open(REPORT_PATH, "a") as f:
                f.write("n=%d dev=%d best=%s\n" % (_total, len(_seen), (_best[1] if _best else "na")))
        except Exception:
            pass
    now = time.ticks_ms()
    for a, v in list(_seen.items()):
        if time.ticks_diff(now, v[0]) > SEEN_TIMEOUT_MS:
            _seen.pop(a, None)
    _draw()


def event(name):
    return False
