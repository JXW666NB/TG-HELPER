# websocket - a minimal RFC 6455 client for this board.
#
# The handshake is one HTTP request and the framing is a handful of byte operations, so it is implemented here
# rather than pulled in. Text and binary frames both work, and send() never blocks on receive.
#
#     from websocket import connect
#     ws = connect("192.168.1.10", 8081, "/chat")
#     ws.send("hello")
#     msg = ws.recv(timeout_ms=100)     # None when nothing arrived yet
#     ws.close()

import socket
import time
import os


class WebSocketError(Exception):
    pass


class WebSocket:
    def __init__(self, sock, host=""):
        self.sock = sock
        self.host = host
        self._buf = b""

    # ---- send -------------------------------------------------------------
    def _send_frame(self, opcode, payload):
        b1 = 0x80 | opcode
        ln = len(payload)
        if ln < 126:
            hdr = bytes([b1, 0x80 | ln])
        elif ln < 65536:
            hdr = bytes([b1, 0x80 | 126]) + ln.to_bytes(2, "big")
        else:
            hdr = bytes([b1, 0x80 | 127]) + ln.to_bytes(8, "big")
        # Client frames must be masked. A fixed mask keeps this dependency-free; RFC 6455 only requires that it
        # looks random enough not to collide with frames.
        mask = b"\x37\xfa\x21\x3d"
        masked = bytes(payload[i] ^ mask[i & 3] for i in range(ln))
        self.sock.sendall(hdr + mask + masked)

    def send(self, msg, binary=False):
        if isinstance(msg, str):
            msg = msg.encode()
        self._send_frame(0x02 if binary else 0x01, msg)

    def ping(self, msg=b""):
        self._send_frame(0x09, msg)

    def close(self, code=1000):
        try:
            self._send_frame(0x08, code.to_bytes(2, "big"))
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass

    # ---- receive ----------------------------------------------------------
    def _read(self, n, deadline):
        while len(self._buf) < n:
            left = deadline - time.time()
            if left <= 0:
                return None
            self.sock.settimeout(max(0.01, left))
            try:
                chunk = self.sock.recv(n - len(self._buf))
            except OSError:
                return None
            if not chunk:
                raise WebSocketError("closed")
            self._buf += chunk
        out, self._buf = self._buf[:n], self._buf[n:]
        return out

    def recv(self, timeout_ms=100):
        """Return a message (str for text frames, bytes for binary), or None if nothing arrived in time."""
        deadline = time.time() + timeout_ms / 1000
        hdr = self._read(2, deadline)
        if hdr is None:
            return None
        opcode = hdr[0] & 0x0F
        masked = hdr[1] & 0x80
        ln = hdr[1] & 0x7F
        if ln == 126:
            ext = self._read(2, deadline)
            if ext is None:
                return None
            ln = int.from_bytes(ext, "big")
        elif ln == 127:
            ext = self._read(8, deadline)
            if ext is None:
                return None
            ln = int.from_bytes(ext, "big")
        mask = b""
        if masked:
            mask = self._read(4, deadline)
            if mask is None:
                return None
        body = self._read(ln, deadline) if ln else b""
        if body is None:
            return None
        if mask:
            body = bytes(body[i] ^ mask[i & 3] for i in range(len(body)))
        if opcode == 0x08:
            raise WebSocketError("closed by peer")
        if opcode == 0x09:
            self._send_frame(0x0A, body)      # pong
            return None
        if opcode in (0x01, 0x02):
            return body.decode() if opcode == 0x01 else body
        if opcode == 0x0A:
            return None
        return body


def connect(host, port, path="/", headers=None, timeout_s=10):
    s = socket.socket()
    s.settimeout(timeout_s)
    s.connect((host, port))
    key = os.urandom(16)
    import binascii
    b64 = binascii.b2a_base64(key).strip().decode()
    req = "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" \
          "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n" % (path, host, port, b64)
    if headers:
        for k, v in headers.items():
            req += "%s: %s\r\n" % (k, v)
    req += "\r\n"
    s.sendall(req.encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(256)
        if not chunk:
            raise WebSocketError("handshake failed")
        buf += chunk
    if b"101" not in buf.split(b"\r\n")[0]:
        raise WebSocketError("handshake refused: %s" % buf.split(b"\r\n")[0].decode(errors="replace"))
    return WebSocket(s, host)
