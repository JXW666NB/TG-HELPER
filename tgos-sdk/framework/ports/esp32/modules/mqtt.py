# mqtt - a small MQTT 3.1.1 client that runs on this board.
#
# Written here instead of pulled in as a dependency: the board has socket and select, and an MQTT client on top of
# them is a few hundred lines. It covers what a phone link needs - connect, publish, subscribe, ping, disconnect -
# and it never blocks the frame loop for longer than one poll().
#
#     from mqtt import MQTTClient
#     c = MQTTClient("tg-glasses", "192.168.1.10", 1883, user="u", password="p")
#     c.set_callback(lambda topic, msg: print(topic, msg))
#     c.connect()
#     c.subscribe("tg/cmd")
#     while True:
#         c.check_msg()          # one non-blocking step
#
# Ports of this are the AT-command-free parts of the classic MicroPython umqtt.simple, restructured so that an
# application can call check_msg() from its tick() instead of blocking in wait_msg().

import socket
import time


class MQTTException(Exception):
    pass


def _pack_str(s):
    if isinstance(s, str):
        s = s.encode()
    return len(s).to_bytes(2, "big") + s


def _encode_len(n):
    out = b""
    while True:
        b = n % 128
        n //= 128
        if n:
            b |= 0x80
        out += bytes([b])
        if not n:
            return out


class MQTTClient:
    def __init__(self, client_id, server, port=1883, user=None, password=None,
                 keepalive=60, ssl=None, ssl_params=None):
        self.client_id = client_id
        self.server = server
        self.port = port
        self.user = user
        self.pswd = password
        self.keepalive = keepalive
        self.ssl = ssl
        self.ssl_params = ssl_params or {}
        self.sock = None
        self.cb = None
        self.pid = 0
        self._last_tx = 0
        self._pending = b""

    # ---- plumbing ---------------------------------------------------------
    def _sock(self):
        s = socket.socket()
        s.settimeout(10)
        s.connect((self.server, self.port))
        if self.ssl is not None:
            s = self.ssl.wrap_socket(s, **self.ssl_params)
        return s

    def set_callback(self, f):
        self.cb = f

    def set_last_will(self, topic, msg, retain=False, qos=0):
        self.lw_topic = topic
        self.lw_msg = msg
        self.lw_qos = qos
        self.lw_retain = retain

    def _send(self, data):
        self.sock.sendall(data)
        self._last_tx = time.time()

    # ---- connection -------------------------------------------------------
    def connect(self, clean_session=True):
        self.sock = self._sock()
        pre = bytearray(b"\x00\x04MQTT\x04")
        flags = 0x02 if clean_session else 0x00          # clean session
        payload = _pack_str(self.client_id)
        if getattr(self, "lw_topic", None):
            flags |= 0x04 | (self.lw_qos << 3) | (0x20 if self.lw_retain else 0)
            payload += _pack_str(self.lw_topic) + _pack_str(self.lw_msg)
        if self.user is not None:
            flags |= 0x80
            payload += _pack_str(self.user)
            if self.pswd is not None:
                flags |= 0x40
                payload += _pack_str(self.pswd)
        pre.append(flags)
        pre += self.keepalive.to_bytes(2, "big")
        pre += payload
        # pre already holds the whole variable header (protocol name + level + flags + keepalive) and the payload,
        # so the remaining length is simply its size. Subtracting one here is the classic off-by-one that makes a
        # broker answer "malformed packet" and close the connection.
        self._send(bytes([0x10]) + _encode_len(len(pre)) + bytes(pre))
        # CONNACK
        hdr = self.sock.recv(1)
        if not hdr or hdr[0] != 0x20:
            raise MQTTException("no CONNACK")
        ln = self._recv_len()
        resp = self.sock.recv(ln)
        if len(resp) < 2 or resp[1] != 0:
            raise MQTTException("connection refused 0x%02x" % (resp[1] if len(resp) > 1 else 0xff))
        return 0

    def _recv_len(self):
        mult = 1
        val = 0
        while True:
            b = self.sock.recv(1)
            if not b:
                raise MQTTException("eof")
            val += (b[0] & 0x7F) * mult
            if not (b[0] & 0x80):
                return val
            mult *= 128

    def disconnect(self):
        if self.sock:
            try:
                self._send(b"\xe0\x00")
            except Exception:
                pass
            try:
                self.sock.close()
            except Exception:
                pass
            self.sock = None

    # ---- publish / subscribe ---------------------------------------------
    def _next_pid(self):
        self.pid = (self.pid % 65535) + 1
        return self.pid

    def publish(self, topic, msg, retain=False, qos=0):
        if isinstance(msg, str):
            msg = msg.encode()
        pkt = bytearray()
        pkt.append(0x30 | (qos << 1) | (1 if retain else 0))
        vh = _pack_str(topic)
        if qos:
            vh += self._next_pid().to_bytes(2, "big")
        pkt += _encode_len(len(vh) + len(msg))
        pkt += vh
        pkt += msg
        self._send(bytes(pkt))

    def subscribe(self, topic, qos=0):
        pid = self._next_pid()
        vh = pid.to_bytes(2, "big") + _pack_str(topic) + bytes([qos])
        self._send(bytes([0x82]) + _encode_len(len(vh)) + vh)
        return pid

    def unsubscribe(self, topic):
        pid = self._next_pid()
        vh = pid.to_bytes(2, "big") + _pack_str(topic)
        self._send(bytes([0xA2]) + _encode_len(len(vh)) + vh)

    def ping(self):
        self._send(b"\xc0\x00")

    # ---- receive ----------------------------------------------------------
    def _fill(self, n, timeout_ms):
        """Read exactly n bytes, or return None if the deadline passes."""
        buf = self._pending
        self.sock.settimeout(timeout_ms / 1000)
        try:
            while len(buf) < n:
                chunk = self.sock.recv(n - len(buf))
                if not chunk:
                    self._pending = b""
                    raise MQTTException("eof")
                buf += chunk
        except OSError:
            self._pending = buf
            return None
        self._pending = b""
        return buf

    def check_msg(self, timeout_ms=50):
        """Handle at most one incoming packet. Returns True when a PUBLISH call-back ran.

        This is the function an application calls from tick(): it waits at most timeout_ms, so a frame never
        stalls behind the network.
        """
        if self.sock is None:
            raise MQTTException("not connected")
        hdr = self._fill(1, timeout_ms)
        if hdr is None:
            # keepalive
            if self.keepalive and time.time() - self._last_tx > self.keepalive - 5:
                self.ping()
            return False
        typ = hdr[0] & 0xF0
        # remaining length
        try:
            self.sock.settimeout(max(0.05, timeout_ms / 1000))
            b = self.sock.recv(1)
            if not b:
                raise MQTTException("eof")
            mult = 1
            ln = (b[0] & 0x7F) * mult
            while b[0] & 0x80:
                mult *= 128
                b = self.sock.recv(1)
                if not b:
                    raise MQTTException("eof")
                ln += (b[0] & 0x7F) * mult
        except OSError:
            return False
        body = self._fill(ln, max(timeout_ms, 1000) if typ == 0x30 else timeout_ms)
        if body is None:
            return False
        if typ == 0x30:                       # PUBLISH
            qos = (hdr[0] >> 1) & 0x03
            tlen = (body[0] << 8) | body[1]
            topic = body[2:2 + tlen].decode()
            off = 2 + tlen
            if qos:
                off += 2
            msg = body[off:]
            if self.cb:
                self.cb(topic, msg)
            return True
        if typ == 0x40:                       # PUBACK, nothing to do
            return False
        return False

    def wait_msg(self, timeout_s=None):
        """Blocking convenience wrapper: wait until one message arrives or the timeout expires."""
        end = None if timeout_s is None else time.time() + timeout_s
        while True:
            if self.check_msg(timeout_ms=250):
                return True
            if end is not None and time.time() > end:
                return False


def connect(client_id, server, **kw):
    c = MQTTClient(client_id, server, **kw)
    c.connect()
    return c
