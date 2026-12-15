"""Minimal WebREPL client for TGOS (no external dependencies).

Implements just enough of RFC6455 to talk to MicroPython's WebREPL:
handshake, masked client frames, unmasked server frames, and the
"Password: " / "\r\nWebREPL connected\r\n>>> " exchange.

Usage:
    python webrepl_client.py [host] [password] ["code to run"]
"""
import base64
import hashlib
import os
import socket
import struct
import sys
import time

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

OP_CONT, OP_TEXT, OP_BIN, OP_CLOSE, OP_PING, OP_PONG = 0x0, 0x1, 0x2, 0x8, 0x9, 0xA


class WS:
    def __init__(self, host, port=8266, timeout=10):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            "GET / HTTP/1.1\r\n"
            "Host: %s:%d\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: %s\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n" % (host, port, key)
        )
        self.sock.sendall(req.encode())
        # read handshake response
        while b"\r\n\r\n" not in self.buf:
            d = self.sock.recv(4096)
            if not d:
                raise RuntimeError("handshake: connection closed")
            self.buf += d
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        if b"101" not in head.split(b"\r\n")[0]:
            raise RuntimeError("handshake failed: %r" % head[:120])
        expect = base64.b64encode(
            hashlib.sha1((key + GUID).encode()).digest()
        ).decode()
        if expect.encode() not in head:
            raise RuntimeError("bad Sec-WebSocket-Accept")

    # ---- framing ---------------------------------------------------------
    def _recv_exact(self, n):
        while len(self.buf) < n:
            d = self.sock.recv(65536)
            if not d:
                raise EOFError("peer closed")
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def send(self, payload, opcode=OP_BIN):
        if isinstance(payload, str):
            payload = payload.encode()
            opcode = OP_TEXT
        header = bytearray([0x80 | opcode])
        n = len(payload)
        if n < 126:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header += struct.pack(">H", n)
        else:
            header.append(0x80 | 127)
            header += struct.pack(">Q", n)
        mask = os.urandom(4)
        header += mask
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def recv(self):
        b1, b2 = self._recv_exact(2)
        opcode = b1 & 0x0F
        masked = b2 & 0x80
        n = b2 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self._recv_exact(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", self._recv_exact(8))[0]
        mask = self._recv_exact(4) if masked else None
        data = self._recv_exact(n) if n else b""
        if mask:
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        if opcode == OP_PING:
            self.send(data, OP_PONG)
            return self.recv()
        return opcode, data

    def read_until_quiet(self, quiet_s=1.0, max_s=15.0):
        out = b""
        t0 = time.time()
        last = time.time()
        while time.time() - t0 < max_s:
            try:
                op, data = self.recv()
            except socket.timeout:
                if time.time() - last > quiet_s:
                    break
                continue
            except EOFError:
                break
            out += data
            last = time.time()
        return out

    def close(self):
        try:
            self.send(b"", OP_CLOSE)
        except Exception:
            pass
        self.sock.close()


def main():
    host = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.107"
    password = sys.argv[2] if len(sys.argv) > 2 else "tgos"
    code = sys.argv[3] if len(sys.argv) > 3 else "print('hello from webrepl')\r\n"

    ws = WS(host)
    print("[ws] handshake ok")

    op, data = ws.recv()
    print("[ws] server says: %r" % data)
    if b"Password" in data:
        # The device reads the password byte by byte and only finishes when it
        # sees CR or LF (extmod/modwebrepl.c), so a terminator is required.
        ws.send(password + "\r\n")
        op, data = ws.recv()
        print("[ws] auth reply: %r" % data)

    print("[ws] running code: %r" % code)
    ws.send(code)
    out = ws.read_until_quiet()
    print("[ws] output:")
    sys.stdout.write(out.decode("utf-8", "replace"))
    print()
    ws.close()


if __name__ == "__main__":
    main()
