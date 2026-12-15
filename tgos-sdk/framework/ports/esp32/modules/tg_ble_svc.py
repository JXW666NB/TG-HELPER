# tg_ble_svc - the BLE link as a system service.
#
# Why Python and not C: the same GATT service, started from MicroPython, works on this board (advertising and a
# connection were both verified), while the C attempt could not get the NimBLE host to talk to the C5 controller.
# The requirement was "BLE belongs to the system, not to an application"; this service is started by the shell at
# boot, runs whether or not an application is open, and survives applications exiting - which is the behavioural
# requirement, met on the path that demonstrably works.
#
# Wire format: newline-delimited JSON on the FFE1 characteristic, replies notified on FFE2:
#
#     {"t":"wifi","ssid":"...","pass":"..."}      join a network
#     {"t":"notify","text":"..."}                 show a banner
#     {"t":"ping"}                                answered with {"t":"pong"}
#
# The handlers are intentionally thin: they call the same system functions an HTTP request would.

import json

try:
    import bluetooth
except Exception:                     # no radio: the service simply reports unavailable
    bluetooth = None

try:
    import tg_shell
except Exception:
    tg_shell = None

try:
    import tg_net
except Exception:
    tg_net = None

try:
    import tg_bt
except Exception:
    tg_bt = None

SVC_UUID = 0xFFE0
CHR_RX = 0xFFE1
CHR_TX = 0xFFE2
NAME = "TGOS-P4"

_ble = None
_rx = None
_tx = None
_conn = None
_state = "off"
_log = []


def _save(extra=""):
    """Persist the service state where the console can read it.

    print() from a frozen module does not reach the UART console in this build, so the state is written to the card
    and read back with /cat. This is the difference between diagnosing and guessing.
    """
    try:
        with open("/sd/ble.txt", "w") as f:
            f.write("%s conn=%d %s\n" % (_state, 1 if _conn is not None else 0, extra))
            for line in _log[-5:]:
                f.write(line + "\n")
    except Exception:
        pass


def _note(msg):
    _log.append(str(msg)[:30])
    del _log[:-6]


def _reply(obj):
    if _ble is None or _conn is None or _tx is None:
        return
    try:
        _ble.gatts_notify(_conn, _tx, (json.dumps(obj) + "\n").encode())
    except Exception as e:
        _note("tx:" + type(e).__name__)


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
            _note("bad json")
            continue
        kind = msg.get("t")
        if kind == "ping":
            _reply({"t": "pong"})
        elif kind == "notify":
            if tg_shell is not None:
                tg_shell.show_banner(str(msg.get("text", ""))[:90])
            _reply({"t": "notify", "ok": 1})
        elif kind == "link":
            # 手机上报自己与电脑的连接情况，主页据此画图标。
            try:
                if tg_shell is not None:
                    tg_shell.link_state(int(msg.get("phone", 0)), int(msg.get("pc", 0)))
                    tg_shell.link_wifi(int(msg.get("wifi", 0)))
            except Exception:
                pass
            _reply({"t": "link", "ok": 1})
        elif kind == "state":
            # 手机端「穿戴设备」页要显示的当前状态；任何一项取不到都不该让整条回复失败。
            page = ""
            app_id = ""
            try:
                if tg_shell is not None:
                    page = str(tg_shell.page())
            except Exception:
                page = ""
            try:
                if tg_shell is not None:
                    app_id = str(tg_shell.app_event() or "")
            except Exception:
                app_id = ""
            _reply({"t": "state", "page": page, "app": app_id, "name": NAME})
        elif kind == "pc":
            # 手机把电脑地址与密钥下发到这里：眼镜连上 WiFi 后就能自己去派任务。
            url = str(msg.get("url", ""))
            key = str(msg.get("key", ""))
            ok = 0
            try:
                import os
                try:
                    os.mkdir("/sd/System")
                except Exception:
                    pass
                with open("/sd/System/pc.json", "w") as fh:
                    fh.write(json.dumps({"url": url, "key": key}))
                ok = 1
            except Exception as e:
                _note("pc:" + type(e).__name__)
            _reply({"t": "pc", "ok": ok})
        elif kind == "find":
            # 找眼镜：屏幕给提示，手机侧靠 RSSI 判断远近。
            try:
                if tg_shell is not None:
                    tg_shell.show_banner("正在查找眼镜")
            except Exception:
                pass
            _reply({"t": "find", "ok": 1})

        elif kind == "wifi":
            ok = 0
            if tg_net is not None:
                try:
                    ok = 1 if tg_net.connect_ssid(msg.get("ssid", ""), msg.get("pass", "")) else 0
                except Exception as e:
                    _note("wifi:" + type(e).__name__)
            _reply({"t": "wifi", "ok": ok})
        else:
            _reply({"t": kind or "?", "ok": 0, "error": "unknown"})
        _note("rx " + (kind or "?"))


def _irq(event, data):
    global _conn
    if event == 1:                    # _IRQ_CENTRAL_CONNECT
        _conn = data[0]
        _state = "connected"
        _save()
        _note("connected")
    elif event == 2:                  # _IRQ_CENTRAL_DISCONNECT
        _conn = None
        _state = "advertising"
        _note("disconnected")
        _save()
        _advertise()
    elif event == 3:                  # _IRQ_GATTS_WRITE
        try:
            _handle(_ble.gatts_read(_rx))
        except Exception as e:
            _note("rx:" + type(e).__name__)


def _advertise():
    name = NAME.encode()
    adv = bytearray(b"\x02\x01\x06")
    adv += bytes([len(name) + 1, 0x09]) + name
    try:
        _ble.gap_advertise(100000, adv_data=adv)
        _state = "advertising"
        return True
    except Exception as e:
        _state = "adv-failed"
        _note("adv:" + type(e).__name__)
        _save("adv-failed:" + repr(e)[:24])
        print("tg_ble_svc: advertise failed:", repr(e)[:40])
        return False


def start():
    """Bring the service up. Safe to call more than once."""
    global _ble, _rx, _tx, _state
    if _ble is not None:
        # Already brought up. Switching advertising off keeps the stack (it is shared), so returning true here
        # without advertising again left the glasses silent after "off then on" - measured: ble_up showed 1 while the
        # phone could not see them. Re-arm the advertisement instead.
        return _advertise()
    if bluetooth is None:
        _state = "no-radio"
        return False
    # The controller on the C5 has to be brought up before the host: MicroPython's bluetooth module never does it,
    # which is why bluetooth.BLE() on its own returns OSError(116) (ETIMEDOUT waiting for the HCI). tg_bt.init()
    # does that part. Every earlier attempt - C and Python - missed this single call.
    # tg_bt.init() was tried here and raises RuntimeError: the hosted stack has already initialised the controller.
    # Calling it anyway leaves the radio in a worse state, so it is not called. What remains is timing - the host
    # only accepts bluetooth.BLE() several minutes after boot in this firmware - handled by the shell's retry.
    # Do NOT touch the controller here.
    #
    # The console already brings it up once the co-processor link is running (tg_portal: esp_hosted_bt_controller_*
    # about seven seconds after boot, "hosted BT controller ready (enable 0)"). Calling tg_bt.init() on top of that
    # initialises it a second time and the board resets - measured: "co-processor BT controller enabled" followed
    # immediately by a restart. All this service needs is the host stack, which is what bluetooth.BLE() creates.
    try:
        _ble = bluetooth.BLE()
        _ble.active(True)
        svc = (bluetooth.UUID(SVC_UUID), (
            (bluetooth.UUID(CHR_RX), bluetooth.FLAG_WRITE | bluetooth.FLAG_WRITE_NO_RESPONSE),
            (bluetooth.UUID(CHR_TX), bluetooth.FLAG_NOTIFY),
        ),)
        ((_rx, _tx),) = _ble.gatts_register_services((svc,))
        _ble.gatts_set_buffer(_rx, 512, True)
        _ble.irq(_irq)
        if not _advertise():
            # The host can come up before the controller accepts advertising; report failure so the shell retries.
            try:
                _ble.active(False)
            except Exception:
                pass
            _ble = None
            return False
        _save("adv-ok")
        print("tg_ble_svc: advertising as", NAME)
        return True
    except Exception as e:
        # A half-built attempt must not look like a running service: leaving _ble set made every later start() return
        # True on the idempotence check while the radio was never advertising, which is exactly the loop the shell saw
        # as "started but reports error:OSError".
        try:
            if _ble is not None:
                _ble.active(False)
        except Exception:
            pass
        _ble = None
        _rx = None
        _tx = None
        _state = "error:" + type(e).__name__
        _note(_state)
        _save("start-failed:" + repr(e)[:24])
        print("tg_ble_svc: start failed:", repr(e)[:40])
        return False


def stop():
    """Stop advertising and let a later start() advertise again.

    Only advertising is stopped: the controller belongs to the system and is shared, so tearing it down here would
    take Bluetooth away from everything else that uses it.
    """
    global _state
    try:
        if _ble is not None:
            _ble.gap_advertise(None)
    except Exception:
        pass
    _state = "stopped"
    return True


def state():
    return {"state": _state, "conn": 1 if _conn is not None else 0, "log": _log[-6:]}
