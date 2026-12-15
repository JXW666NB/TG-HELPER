# btgatt - can the board act as a BLE peripheral with its own GATT service?
#
# This is the fact that decides whether BLE provisioning is possible at all over the C5 co-processor: the HCI runs
# across SDIO, so "advertise" and "register a service" are not free assumptions. The screen reports what happened,
# and a phone (or a PC script) must see the service before this counts.

import bluetooth
import tg_display as d

BE = bluetooth.BLE()
_state = ["starting"]
_w = None
_n = None


def _irq(event, data):
    if event == 3:                      # _IRQ_GATTS_WRITE
        try:
            val = BE.gatts_read(_w)
            _state.append("rx:" + repr(val)[:18])
        except Exception as e:
            _state.append("rxerr")


def start():
    del _state[:]
    try:
        BE.active(True)
    except Exception as e:
        _state.append("active:" + repr(e)[:16])
        return
    try:
        svc = (bluetooth.UUID(0xFFE0), (
            (bluetooth.UUID(0xFFE1), bluetooth.FLAG_WRITE | bluetooth.FLAG_READ),
            (bluetooth.UUID(0xFFE2), bluetooth.FLAG_NOTIFY),
        ),)
        global _w, _n
        ((_w, _n),) = BE.gatts_register_services((svc,))
        BE.gatts_set_buffer(_w, 256, True)
        BE.irq(_irq)
        _state.append("gatt ok")
    except Exception as e:
        _state.append("gatt:" + repr(e)[:16])
        return
    try:
        name = b"TGOS-P4"
        adv = bytearray(b"\x02\x01\x06")
        adv += bytes([len(name) + 1, 0x09]) + name
        BE.gap_advertise(100000, adv_data=adv)
        _state.append("adv ok")
    except Exception as e:
        _state.append("adv:" + repr(e)[:16])
    try:
        (addr, ) = BE.config("mac")[0], 
        _state.append("mac ok")
    except Exception:
        pass


def _draw():
    d.clear(0x0000)
    d.text(4, 2, "BLE GATT", 0x07E0, 1)
    y = 16
    for l in _state[-5:]:
        d.text(4, y, str(l)[:26], 0xFFFF, 1)
        y += 10
    d.flush()


def tick():
    _draw()


def event(name):
    return name in ("back", "right")
