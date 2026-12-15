# btscan - scan for six seconds, print the outcome and append it to the card.
#
# Two reports on purpose. The serial line is what actually gets read during testing, because the console can see it
# directly; the file exists so a result survives without a serial connection, but card writes have wedged the storage
# layer more than once on this board, so a failed write must never stop the scan from being reported.

import bluetooth
import time

REPORT = "/sd/AppData/btscan.txt"

_n = 0
_rssi = []
_done = False
_said = False


def _irq(ev, data):
    global _n, _done
    if ev == 5:
        _n += 1
        if len(_rssi) < 8:
            _rssi.append(data[3])
    elif ev == 6:
        _done = True


def start():
    b = bluetooth.BLE()
    b.active(True)
    b.irq(_irq)
    b.gap_scan(6000, 30000, 15000, True)


def tick():
    global _said
    if _done and not _said:
        _said = True
        line = "count=%d rssi=%s" % (_n, ",".join(str(x) for x in _rssi))
        print("PROBE " + line)
        try:
            with open(REPORT, "a") as f:
                f.write(line + "\n")
        except Exception:
            pass


def stop():
    pass


def event(name):
    return False
