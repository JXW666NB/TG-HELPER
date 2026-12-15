# https - one HTTPS request, on top of socket and ssl.
#
# The board already carries the full mbedTLS certificate bundle and skips verification for local testing
# (ESP_TLS_INSECURE), so a client is a handful of lines. This exists so applications do not each reinvent the
# handshake and the header parsing.
#
#     import https
#     status, body = https.get("example.com", "/", timeout_s=15)
#     status, body = https.post("api.local", "/v1/cmd", b'{"a":1}', content_type="application/json")

import socket
import ssl


def request(host, path, method="GET", body=None, headers=None, port=443,
            use_tls=True, cadata=None, timeout_s=15):
    s = socket.socket()
    s.settimeout(timeout_s)
    s.connect((host, port))
    if use_tls:
        # Two signatures in the wild: some ports take server_hostname and cadata as keywords, the classic one takes
        # positional cert_reqs/cadata. Try the keyword form first and fall back, instead of assuming one.
        try:
            kw = {"server_hostname": host}
            if cadata is not None:
                kw["cadata"] = cadata
            s = ssl.wrap_socket(s, **kw)
        except TypeError:
            s = ssl.wrap_socket(s)
    req = "%s %s HTTP/1.0\r\nHost: %s\r\n" % (method, path, host)
    if headers:
        for k, v in headers.items():
            req += "%s: %s\r\n" % (k, v)
    if body is not None and "Content-Length" not in (headers or {}):
        req += "Content-Length: %d\r\n" % len(body)
    req += "Connection: close\r\n\r\n"
    s.sendall(req.encode())
    if body is not None:
        s.sendall(body)
    data = b""
    while True:
        try:
            chunk = s.recv(1024)
        except OSError:
            break
        if not chunk:
            break
        data += chunk
        if len(data) > 512 * 1024:
            break
    try:
        s.close()
    except Exception:
        pass
    head, _, payload = data.partition(b"\r\n\r\n")
    first = head.split(b"\r\n")[0].decode(errors="replace") if head else ""
    status = 0
    parts = first.split(" ")
    if len(parts) > 1 and parts[1].isdigit():
        status = int(parts[1])
    return status, payload


def get(host, path="/", **kw):
    return request(host, path, "GET", **kw)


def post(host, path, body, content_type="application/octet-stream", **kw):
    headers = kw.pop("headers", {}) or {}
    headers["Content-Type"] = content_type
    return request(host, path, "POST", body=body, headers=headers, **kw)
