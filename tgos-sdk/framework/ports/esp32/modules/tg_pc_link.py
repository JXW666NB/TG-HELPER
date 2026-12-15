"""Bridge to the computer's TGH agent, pumped from the shell's idle loop.

The PC cannot dial the glasses, so the glasses poll: fetch the inbox, and when a question arrives put it on screen with
the system dialog and send the wearer's gesture back. Everything here is non-blocking, because this runs on the same
interpreter that draws the UI - a blocking read would freeze the panel.

Only http:// is supported on purpose: the address comes from the phone over BLE and a plain socket client keeps the
firmware free of a TLS stack on this path.
"""

import json
import socket
import time

try:
    import tg_shell
except Exception:
    tg_shell = None

_CFG = "/sd/System/pc.json"
_CFG_ALT = "/pc.json"

_state = {
    "sock": None,
    "phase": 0,          # 0 idle, 1 sending, 2 reading
    "buf": b"",
    "due_ms": 0,         # next poll time
    "since": 0,
    "ask_id": "",
    "asking": 0,
    "host": "",
    "port": 80,
    "key": "",
    "path": "",
    "method": "GET",
    "body": b"",
    "last_err": "",
    "polls": 0,
}

POLL_MS = 2500
ANSWER_HOLD_MS = 2500


def _cfg():
    # NVS first: the phone writes the computer address there and a wedged card cannot lose it.
    try:
        if tg_shell is not None:
            url = str(tg_shell.pc_url() or "")
            if url.startswith("http://"):
                rest = url[7:]
                if "/" in rest:
                    rest = rest.split("/")[0]
                host, _, port = rest.partition(":")
                return {"host": host, "port": int(port) if port else 80,
                        "key": str(tg_shell.pc_key() or "")}
    except Exception:
        pass
    c = None
    for path in (_CFG, _CFG_ALT):
        try:
            with open(path, "r") as fh:
                c = json.loads(fh.read())
            break
        except Exception:
            continue
    if c is None:
        return None
    url = str(c.get("url") or "")
    if not url.startswith("http://"):
        return None
    rest = url[7:]
    if "/" in rest:
        rest = rest.split("/")[0]
    host, _, port = rest.partition(":")
    return {
        "host": host,
        "port": int(port) if port else 80,
        "key": str(c.get("key") or ""),
    }


def _open(st, path, method="GET", body=b""):
    try:
        s = socket.socket()
        s.setblocking(False)
        s.connect((st["host"], st["port"]))
    except OSError as e:
        _state["last_err"] = "connect " + str(e)
        return None
    _state["sock"] = s
    _state["path"] = path
    _state["method"] = method
    _state["body"] = body
    _state["buf"] = b""
    _state["phase"] = 1
    return s


def _close():
    s = _state.get("sock")
    if s is not None:
        try:
            s.close()
        except Exception:
            pass
    _state["sock"] = None
    _state["phase"] = 0


def _request_bytes():
    key = _state["key"]
    head = "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n" % (
        _state["method"], _state["path"], _state["host"])
    if key:
        head += "X-API-Key: %s\r\n" % key
    head += "X-Device-Name: TGOS-P4\r\nX-Device-Kind: glasses\r\n"
    body = _state["body"]
    if body:
        head += "Content-Type: application/json\r\nContent-Length: %d\r\n" % len(body)
    head += "\r\n"
    return head.encode() + body


def _handle_inbox(text):
    """Find the first queued question and put it on screen."""
    try:
        data = json.loads(text)
    except Exception:
        return
    msgs = ((data.get("data") or {}).get("messages")) or []
    for m in msgs:
        if m.get("kind") != "ask":
            continue
        payload = m.get("payload") or {}
        ask_id = str(payload.get("ask_id") or "")
        text_q = str(payload.get("text") or "")
        kind = int(payload.get("kind") or 0)
        if ask_id and ask_id != _state["ask_id"]:
            _state["ask_id"] = ask_id
            _state["asking"] = 1
            try:
                if tg_shell is not None:
                    tg_shell.ask_show(text_q, kind)
            except Exception as e:
                _state["last_err"] = "ask " + str(e)
        break


def _send_answer(ans):
    st = _cfg()
    if st is None:
        return
    body = json.dumps({"ask_id": _state["ask_id"], "answer": ans}).encode()
    _open(st, "/api/glasses/answer", "POST", body)


def pump():
    """Call this often from the idle loop: it never blocks and never raises."""
    now = time.ticks_ms()
    try:
        if _state["asking"]:
            ans = 0
            try:
                if tg_shell is not None:
                    ans = int(tg_shell.ask_answer())
            except Exception:
                ans = 0
            if ans in (1, 2):
                _state["asking"] = 0
                _state["since"] = 0
                _send_answer(ans)
                _state["due_ms"] = now + ANSWER_HOLD_MS
                return
            if time.ticks_diff(now, _state["due_ms"]) < 0:
                return

        if _state["phase"] == 0:
            if time.ticks_diff(now, _state["due_ms"]) < 0:
                return
            st = _cfg()
            if st is None:
                _state["due_ms"] = now + 4000
                return
            _state["host"] = st["host"]
            _state["port"] = st["port"]
            _state["key"] = st["key"]
            if _open(st, "/api/glasses/inbox?since=%d&limit=4" % _state["since"]) is None:
                _state["due_ms"] = now + 4000
            return

        if _state["phase"] == 1:
            try:
                _state["sock"].send(_request_bytes())
                _state["phase"] = 2
            except OSError:
                _close()
                _state["due_ms"] = now + 4000
            return

        if _state["phase"] == 2:
            try:
                chunk = _state["sock"].recv(512)
            except OSError:
                chunk = None
            if chunk:
                _state["buf"] += chunk
                if len(_state["buf"]) > 4096:
                    _close()
                    _state["due_ms"] = now + POLL_MS
                return
            if chunk == b"" or chunk is None:
                text = _state["buf"].decode("utf-8", "replace")
                _close()
                _state["polls"] += 1
                _state["due_ms"] = now + POLL_MS
                if "200" in text.split("\r\n", 1)[0]:
                    brace = text.find("{")
                    if brace >= 0:
                        if "/inbox" in _state["path"]:
                            _handle_inbox(text[brace:])
            return
    except Exception as e:
        _close()
        _state["last_err"] = str(e)
        _state["due_ms"] = time.ticks_ms() + 4000


def state():
    st = _cfg()
    return json.dumps({
        "configured": st is not None,
        "host": st["host"] if st else "",
        "polls": _state["polls"],
        "asking": _state["asking"],
        "ask_id": _state["ask_id"],
        "last_err": _state["last_err"],
    })
