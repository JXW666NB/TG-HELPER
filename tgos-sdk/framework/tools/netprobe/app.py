# Probe app v0.4: UDP round trip, TCP connect, Bluetooth availability.
#
# v0.3 only reported "udp: sent" - sendto() returning is not the same as the datagram arriving. This version
# sends three numbered datagrams, then listens for a reply from the PC on the same socket, so the result says
# whether UDP works in one direction, both, or neither.

import sys
import tg_display as d

LABEL = "网络探测"
HOST = "192.168.137.1"
UDP_PORT = 9999

_lines = []


def _log(msg):
    _lines.append(str(msg))


def _save():
    for path in ("/sd/AppData/netprobe.txt", "/sd/Incoming/netprobe.txt"):
        try:
            f = open(path, "w")
            for l in _lines:
                f.write(l + "\n")
            f.close()
            _log("saved %s" % path)
            return
        except Exception as e:
            _log("save %s: %s" % (path.split("/")[-2], repr(e)[:18]))


def _probe():
    del _lines[:]
    try:
        import socket
        _log("socket: ok")
    except Exception as e:
        _log("socket: %s" % repr(e)[:24])
        _save()
        return

    # ---- UDP: three sends, then wait for an echo ----
    try:
        import socket
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.settimeout(3)
        try:
            u.bind(("0.0.0.0", UDP_PORT))
        except Exception:
            pass
        sent = 0
        for i in range(3):
            try:
                n = u.sendto(b"TGOS-UDP-%d" % i, (HOST, UDP_PORT))
                if n and n > 0:
                    sent += 1
            except Exception as e:
                _log("udp send%d: %s" % (i, repr(e)[:18]))
                break
        _log("udp sent: %d/3" % sent)
        try:
            data, addr = u.recvfrom(256)
            _log("udp back: %s" % data[:14])
        except Exception as e:
            _log("udp back: %s" % type(e).__name__)
        u.close()
    except Exception as e:
        _log("udp: %s" % repr(e)[:24])

    # ---- TCP ----
    try:
        import socket
        t = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        t.settimeout(3)
        t.connect((HOST, 5001))
        t.send(b"TGOS-TCP-PROBE\n")
        t.close()
        _log("tcp: connected")
    except Exception as e:
        _log("tcp: %s" % repr(e)[:24])

    # ---- Bluetooth ----
    try:
        import bluetooth
        _log("bt module: ok")
        try:
            ble = bluetooth.BLE()
            ble.active(True)
            _log("bt radio: ON")
        except Exception as e:
            _log("bt radio: %s" % repr(e)[:22])
    except Exception as e:
        _log("bt module: %s" % repr(e)[:22])

    try:
        _log("ver %s" % sys.version.split()[0])
    except Exception:
        pass
    _save()


def _draw():
    d.clear(0x0000)
    d.text(4, 2, "网络/蓝牙 v0.4", 0x07E0, 1)
    y = 15
    for l in _lines[:9]:
        d.text(4, y, l[:27], 0xFFFF)
        y += 7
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
