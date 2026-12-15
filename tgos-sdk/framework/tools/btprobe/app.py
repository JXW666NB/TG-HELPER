# btprobe2 - which scan parameters does this controller accept?
#
# btprobe showed HCI alive (mac read), MTU fine and advertising fine, with only gap_scan refused:
# BLE_ERR_MEM_CAPACITY on LE Set Scan Parameters. That points at the scan parameters themselves rather than at the
# radio, so this walks the duty cycle from 100% down and reports which shapes the controller takes.

import time
import tg_display as d
import tg_dev

_OWNER = "app"
_lines = []


def _log(m):
    _lines.append(str(m))


def _try(ble, tag, dur, interval, window):
    try:
        ble.gap_scan(dur, interval, window)
        ble.gap_scan(None)
        _log("%s: ok" % tag)
        return True
    except Exception as e:
        _log("%s: %s" % (tag, repr(e)[:13]))
        return False


def _probe():
    del _lines[:]
    if tg_dev.acquire("ble", _OWNER) != 0:
        _log("radio: busy")
        return
    ble = None
    try:
        import bluetooth
        ble = bluetooth.BLE()
        ble.active(True)
        _log("active: ok")
        # window == interval is a continuous scan and needs a dedicated context; halve the duty first, then keep
        # halving. interval_us and window_us are what the controller uses to size its scan memory.
        got = False
        for tag, dur, iv, win in (
            ("w50%", 1000, 100000, 50000),
            ("w25%", 1000, 100000, 25000),
            ("def", 1000, None, None),
        ):
            if win is None:
                try:
                    ble.gap_scan(dur)
                    ble.gap_scan(None)
                    _log("%s: ok" % tag)
                    got = True
                except Exception as e:
                    _log("%s: %s" % (tag, repr(e)[:13]))
            else:
                got = _try(ble, tag, dur, iv, win) or got
            if got:
                break
        if not got:
            _log("no parameters accepted")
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
    d.text(4, 2, "扫描参数探测", 0x07E0, 1)
    y = 15
    for l in _lines[:9]:
        d.text(4, y, l[:27], 0xFFFF)
        y += 8
    d.flush()


def start():
    _probe()
    _draw()


def tick():
    pass


def event(name):
    if name == "back":
        return True
    if name in ("forward", "up"):
        _probe()
        _draw()
    return False
