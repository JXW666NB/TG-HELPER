# blesvc - the BLE link, run as a system application.
#
# Measured reason this exists rather than living in the shell: bluetooth.BLE() succeeds from this context and fails
# with OSError(116) ETIMEDOUT from the shell's supervisor loop, on the same task and the same firmware. Rather than
# keep guessing, the service uses the context that works; the shell launches it at boot on a fresh device, which is
# exactly the case provisioning needs (no WiFi yet, no application running).
#
# Commands on FFE1, newline-delimited JSON; replies notified on FFE2:
#     {"t":"ping"}                              -> {"t":"pong"}
#     {"t":"notify","text":"..."}               -> banner on screen
#     {"t":"wifi","ssid":"...","pass":"..."}    -> join a network

import bluetooth
import json
import time

try:
    import tg_net
except Exception:
    tg_net = None
try:
    import tg_shell
except Exception:
    tg_shell = None
try:
    import tg_display as d
except Exception:
    d = None

def _stage(tag):
    """Write progress where the console can read it: /cat?path=/sd/ble.txt.

    The panel stays blank when this application fails, so the card is the only reliable channel - the same trick that
    made the shell-side service diagnosable."""
    try:
        with open("/sd/ble.txt", "a") as f:
            f.write(tag + "\n")
    except Exception:
        pass


_stage("import-start")
_ble = None
_rx = None
_tx = None
_conn = None
_lines = []
_last_adv = 0
_adv_tries = 0
_last_cmd = ""
_last_text = ""


def _note(m):
    _lines.append(str(m)[:24])
    del _lines[:-4]


def _set_last(msg):
    global _last_cmd, _last_text
    _last_cmd = str(msg.get("t", "?"))
    if "text" in msg:
        _last_text = str(msg.get("text"))[:26]
    elif "ssid" in msg:
        _last_text = "ssid:" + str(msg.get("ssid"))[:20]


def _reply(obj):
    if _ble is None or _conn is None or _tx is None:
        return
    try:
        _ble.gatts_notify(_conn, _tx, (json.dumps(obj) + "\n").encode())
    except Exception:
        pass


def _handle(raw):
    try:
        text = raw.decode() if isinstance(raw, (bytes, bytearray)) else str(raw)
    except Exception:
        return
    for line in text.split("\n"):
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except Exception:
            continue
        kind = msg.get("t")
        _set_last(msg)
        _note("rx " + str(kind))
        if kind == "ping":
            _reply({"t": "pong"})
        elif kind == "notify":
            if tg_shell is not None:
                try:
                    tg_shell.show_banner(str(msg.get("text", ""))[:80])
                except Exception:
                    pass
            _reply({"t": "notify", "ok": 1})
        elif kind == "wifi":
            ok = 0
            if tg_net is not None:
                try:
                    ok = 1 if tg_net.connect_ssid(msg.get("ssid", ""), msg.get("pass", "")) else 0
                except Exception:
                    pass
            _reply({"t": "wifi", "ok": ok})
        else:
            _reply({"t": kind or "?", "ok": 0})


def _irq(event, data):
    global _conn
    if event == 1:
        _conn = data[0]
        _note("connected")
    elif event == 2:
        _conn = None
        _note("disconnected")
        _advertise()
    elif event == 3:
        try:
            _handle(_ble.gatts_read(_rx))
        except Exception:
            pass


def _advertise():
    _stage("advertising")
    name = b"TGOS-P4"
    adv = bytearray(b"\x02\x01\x06")
    adv += bytes([len(name) + 1, 0x09]) + name
    try:
        _ble.gap_advertise(100000, adv_data=adv)
        _note("advertising")
    except Exception as e:
        _note("adv:" + type(e).__name__)


def start():
    global _ble, _rx, _tx
    del _lines[:]
    _stage("start")
    try:
        _ble = bluetooth.BLE()
        _ble.active(True)
        svc = (bluetooth.UUID(0xFFE0), (
            (bluetooth.UUID(0xFFE1), bluetooth.FLAG_WRITE | bluetooth.FLAG_WRITE_NO_RESPONSE),
            (bluetooth.UUID(0xFFE2), bluetooth.FLAG_NOTIFY),
        ),)
        ((_rx, _tx),) = _ble.gatts_register_services((svc,))
        _ble.gatts_set_buffer(_rx, 512, True)
        _ble.irq(_irq)
        _advertise()
    except Exception as e:
        _note(type(e).__name__)
        _stage("start-failed:" + repr(e)[:30])


def _draw():
    if d is None:
        return
    d.clear(0x0000)
    d.text(4, 2, "BT SERVICE", 0x07E0, 1)
    y = 16
    info = "".join(["%s=%.1fdB " % (n, r) for n, r in []])
    d.text(4, y, ("last: " + _last_cmd)[:26], 0xFFFF, 1)
    y += 11
    d.text(4, y, _last_text[:26], 0x07FF, 1)
    y += 13
    for l in _lines[-3:]:
        d.text(4, y, str(l)[:26], 0x8C71, 1)
        y += 10
    d.flush()


def tick():
    try:
        _draw()
    except Exception as e:
        _stage("tick-failed:" + repr(e)[:26])


def event(name):
    return False
