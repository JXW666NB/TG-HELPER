# -*- coding: utf-8 -*-
"""局域网广播发现（独立进程）。

三端都不配置固定地址：手机和眼镜在广播域里自报家门，这台电脑应答并把它们记进在线表。
单独跑成进程，是因为把它塞进启动器的桥接函数里失败过两次，而这一段本身不依赖 Flask。

协议（与 TGOS_APP_DESIGN.md 第 27 章一致）：
  收到 "TGH-DISCOVER"    → 回 {"tgh":1,"kind":"pc","name":<主机名>,"port":5001}
  收到 "TGOS-DISCOVER"   → 回同样内容（眼镜的探测也由电脑应答，便于互相发现）
  收到 JSON 公告          → 记录到 ~/.tgh_devices.json（kind/name/ip/port/last_seen）
"""
import json
import os
import socket
import threading
import time

PORT = 9999
STATE = os.path.join(os.path.expanduser("~"), ".tgh_devices.json")
LOCK = threading.Lock()
TTL = 90.0


def _load():
    try:
        with open(STATE, "r", encoding="utf-8") as fh:
            return json.load(fh)
    except Exception:
        return {}


def _save(devices):
    try:
        with open(STATE, "w", encoding="utf-8") as fh:
            json.dump(devices, fh, ensure_ascii=False, indent=2)
    except Exception:
        pass


def _note(payload, addr):
    try:
        info = json.loads(payload)
    except Exception:
        return False
    if not isinstance(info, dict):
        return False
    kind = str(info.get("kind") or "").strip().lower()
    if kind not in ("phone", "glasses", "pc", "tablet", "lamp", "gateway"):
        return False
    ip = addr[0]
    if ip.startswith("127."):
        return True
    rec = {
        "kind": kind,
        "name": str(info.get("name") or ip)[:64],
        "port": int(info.get("port") or 0),
        "ip": ip,
        "caps": list(info.get("caps") or [])[:8],
        "fw": str(info.get("fw") or "")[:24],
        "parent": str(info.get("parent") or "")[:64],
        "last_seen": time.time(),
    }
    with LOCK:
        devices = _load()
        devices[ip] = rec
        now = time.time()
        for k in [k for k, v in devices.items() if now - float(v.get("last_seen", 0)) > TTL]:
            devices.pop(k, None)
        _save(devices)
    print("[discovery] %s %s %s" % (kind, rec["name"], ip), flush=True)
    return True


def _local_ip_for(peer):
    """本机连向 peer 时使用的源 IP（广播发现应答里 api 必须是电脑自己的 IP）。"""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect((peer, 9))
            return s.getsockname()[0]
        finally:
            s.close()
    except Exception:
        return ""


def main():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    sock.bind(("0.0.0.0", PORT))
    print("[discovery] UDP %d 监听中" % PORT, flush=True)
    while True:
        try:
            data, addr = sock.recvfrom(2048)
        except Exception:
            continue
        text = data.decode("utf-8", "replace").strip()
        if not text:
            continue
        if text.startswith("TGH-DISCOVER") or text.startswith("TGOS-DISCOVER"):
            reply = json.dumps({
                "tgh": 1, "kind": "pc", "name": socket.gethostname(),
                "port": 5001, "api": "http://%s:5001" % (_local_ip_for(addr[0]) or "127.0.0.1"),
            }).encode("utf-8")
            try:
                sock.sendto(reply, addr)
            except Exception:
                pass
            continue
        _note(text, addr)


if __name__ == "__main__":
    main()
