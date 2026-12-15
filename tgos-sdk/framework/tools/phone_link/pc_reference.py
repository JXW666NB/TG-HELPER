#!/usr/bin/env python3
"""Reference client for the TGOS phone link, as a phone would implement it.

Every command here has been run against the board; this file is the executable form of the protocol in
TGOS_APP_DESIGN.md section 18, so an Android implementation has something to copy rather than interpret.

    python pc_reference.py --host 192.168.1.50 status
    python pc_reference.py --host 192.168.1.50 notify "Phone: 3 new messages"
    python pc_reference.py --host 192.168.1.50 install http://192.168.1.10:8090/app.tgp
    python pc_reference.py --host 192.168.1.50 ota-info
    python pc_reference.py --host 192.168.1.50 ota-push build/micropython.bin --activate
    python pc_reference.py --host 192.168.1.50 wifi --ssid MyNet --pass secret --dry-run

Notes that cost time to learn and are therefore written down:
  * /wifi answers BEFORE switching the radio; the device goes away for a few seconds afterwards, which is normal.
  * /link/install is asynchronous: poll GET /link/install until state is done or failed.
  * /ota takes the raw image as the body; activation only takes effect on the next reset.
"""

import argparse
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request


class Device:
    def __init__(self, host, port=80, timeout=30):
        self.base = "http://%s:%d" % (host, port)
        self.timeout = timeout
        # A desktop behind a proxy would otherwise try to CONNECT to the device.
        self.opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def _req(self, path, data=None, method=None, ctype="application/json"):
        req = urllib.request.Request(self.base + path, data=data, method=method,
                                     headers={"Content-Type": ctype} if data is not None else {})
        with self.opener.open(req, timeout=self.timeout) as r:
            body = r.read()
        try:
            return json.loads(body.decode())
        except Exception:
            return {"raw": body[:200].decode("utf-8", "replace")}

    def ctl(self):
        return self._req("/ctl")

    def notify(self, text):
        return self._req("/notify", json.dumps({"text": text}).encode())

    def notify_state(self):
        return self._req("/notify")

    def wifi(self, ssid, password, dry=False):
        path = "/wifi" + ("?dry=1" if dry else "")
        return self._req(path, json.dumps({"ssid": ssid, "pass": password}).encode())

    def install_from_url(self, url, poll_s=1.5, timeout_s=60):
        q = urllib.parse.quote(url, safe=":/.")
        started = self._req("/link/install?url=" + q, b"", method="POST", ctype="text/plain")
        if started.get("ok") != 1:
            return started
        deadline = time.time() + timeout_s
        last = {}
        while time.time() < deadline:
            time.sleep(poll_s)
            last = self._req("/link/install")
            if last.get("state") in ("done", "failed"):
                return last
        return {"state": "timeout", "last": last}

    def ota_info(self):
        return self._req("/ota")

    def ota_push(self, path, activate=True):
        with open(path, "rb") as f:
            image = f.read()
        q = "/ota?activate=%d" % (1 if activate else 0)
        return self._req(q, image, method="POST", ctype="application/octet-stream")

    def power(self):
        return self._req("/power")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, default=80)
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status")
    p = sub.add_parser("notify"); p.add_argument("text")
    p = sub.add_parser("wifi")
    p.add_argument("--ssid", required=True)
    p.add_argument("--pass", dest="password", default="")
    p.add_argument("--dry-run", action="store_true")
    p = sub.add_parser("install"); p.add_argument("url")
    sub.add_parser("ota-info")
    p = sub.add_parser("ota-push")
    p.add_argument("file")
    p.add_argument("--activate", action="store_true")

    a = ap.parse_args()
    dev = Device(a.host, a.port)

    if a.cmd == "status":
        d = dev.ctl()
        print("apps      :", d.get("apps"))
        print("page      :", (d.get("state") or {}).get("page"))
        print("fps       :", (d.get("draw") or {}).get("fps"))
        print("power     :", dev.power())
        print("ota       :", dev.ota_info())
    elif a.cmd == "notify":
        print(dev.notify(a.text))
    elif a.cmd == "wifi":
        print(dev.wifi(a.ssid, a.password, dry=a.dry_run))
    elif a.cmd == "install":
        print(dev.install_from_url(a.url))
    elif a.cmd == "ota-info":
        print(dev.ota_info())
    elif a.cmd == "ota-push":
        print(dev.ota_push(a.file, activate=a.activate))
    return 0


if __name__ == "__main__":
    sys.exit(main())
