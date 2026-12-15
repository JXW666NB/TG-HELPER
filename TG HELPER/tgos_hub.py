# -*- coding: utf-8 -*-
"""TGOS 设备接入（入网 / 绑定 / 控制 / 同步到 TG Home 设备面板）。

协议（与设备侧 tg_lan 模块一致）：
  发现    设备开机后向 255.255.255.255:9999 和本网段定向广播（如 192.168.137.255）广播 JSON
          （未绑定每 2 秒；已绑定/已确认后每 15 秒低频公告）
          电脑向本机各网段广播 "TGOS-DISCOVER"，并逐个主机做 unicast 探测（全网段扫描）
  入职    PC -> 设备:9999  {"tg_join":1,"pc":"<主机名>","nonce":"<随机>"}
          设备 -> PC        {"tg_join_ack":1,"ip":"...","port":1225,"nonce":"<回显>","profile":{...}}
  设备自述 profile: {"device_type":"bool|complex","controls":[{"name":"开灯","cmd":"on"},...]}
          设备在发现/入职/绑定/查询响应里主动上报自己的类型和按钮定义，
          TG Home 据此在设备面板里自动生成与手动设备一样的卡片和按钮。
  绑定    PC -> http://<device>:1225/bind  POST {"key":"<64 hex>","pc":"<主机名>"}
          设备返回 {"ok":1,"bound":1,"key_id":"<sha256(key) 前16位>","name":"...","profile":{...}}
  控制    GET http://<device>:80/state, /cmd?cmd=on|off|brightness=NN|angle=NN|color=XX
  解绑    POST http://<device>:1225/unbind
  同步    绑定/解绑/查询设备时，自动把设备写进 TG Home 设备表（iot_manager / devices.json），
          protocol 记为 "tgos"，按钮来自设备上报的 profile。

本模块只依赖标准库，供 web_api_server.py / api_server.py 调用。"""
import json
import os
import secrets
import socket
import time
import urllib.error
import urllib.parse
import urllib.request

DISCOVER_PORT = 9999
BIND_PORT = 1225
STORE = os.path.join(os.path.expanduser("~"), ".tgh_tgos.json")
_NAME = socket.gethostname() or "TGH-PC"
_TIMEOUT = 8
_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


# ------------------------------------------------------------------ 存储

def _load():
    try:
        with open(STORE, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def _save(data):
    try:
        with open(STORE, "w", encoding="utf-8") as fh:
            json.dump(data, fh, ensure_ascii=False, indent=2)
        return True
    except Exception:
        return False


# ------------------------------------------------------------------ 网络

def _http(method, url, body=None, timeout=_TIMEOUT):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with _OPENER.open(req, timeout=timeout) as resp:
        raw = resp.read().decode("utf-8", "ignore")
    return json.loads(raw) if raw.strip().startswith("{") else {"raw": raw}


def _local_interfaces():
    """解析 ipconfig，返回 [(本机 ip, IPv4Network), ...]（跳过回环与 169.254 链路本地地址）。"""
    import ipaddress
    import re as _re
    import subprocess as _sp
    found = []
    try:
        out = _sp.run(["ipconfig"], capture_output=True, text=True, encoding="mbcs", errors="ignore", timeout=6).stdout
    except Exception:
        return found
    ip = None
    for line in out.splitlines():
        m = _re.search(r"IPv4[^:]*:\s*([0-9.]+)", line)
        if m:
            ip = m.group(1)
            continue
        m = _re.search(r"(?:Subnet Mask|\u5b50\u7f51\u63a9\u7801)[^:]*:\s*([0-9.]+)", line)
        if m and ip:
            try:
                if not ip.startswith("127.") and not ip.startswith("169.254."):
                    found.append((ip, ipaddress.IPv4Network("%s/%s" % (ip, m.group(1)), strict=False)))
            except Exception:
                pass
            ip = None
    return found


def _local_broadcasts():
    """本机各网卡的定向广播地址（如 192.168.137.255）+ 255.255.255.255。"""
    found = []
    for _ip, net in _local_interfaces():
        b = str(net.broadcast_address)
        if b not in found and net.prefixlen < 31:
            found.append(b)
    if "255.255.255.255" not in found:
        found.append("255.255.255.255")
    return found


def _sweep_targets(interfaces, max_hosts=1024):
    """全网段扫描目标：每个本机网段的全部主机地址（/24 及更小网段全覆盖；
    比 /24 更大的网段只扫本机所在 /24，避免一次发几万个包），总量封顶 max_hosts。"""
    import ipaddress
    targets = []
    seen = set()
    for ip, net in interfaces:
        if net.prefixlen >= 24:
            nets = [net]
        else:
            nets = [ipaddress.IPv4Network("%s/24" % ip, strict=False)]
        for n in nets:
            for host in n.hosts():
                h = str(host)
                if h not in seen and h != ip:
                    seen.add(h)
                    targets.append(h)
                    if len(targets) >= max_hosts:
                        return targets
    return targets


def scan(timeout=3.0):
    """全网段扫描 TGOS 设备：
    1) 向本机每个网段的定向广播地址 + 255.255.255.255 发 TGOS-DISCOVER（每 0.8 秒重发一次）
    2) 向本机各网段的每个主机地址发 unicast TGOS-DISCOVER（每 1.2 秒重扫一次，覆盖 /24）
    3) 同时向已绑定过的 IP 发探测，网络受限时也能刷新已知设备
    返回列表（按 IP 去重），每项包含设备在发现应答里上报的 profile。"""
    devices = {}
    interfaces = _local_interfaces()
    broadcasts = _local_broadcasts()
    targets = _sweep_targets(interfaces)
    for ip in list(_load().keys()):
        if ip not in targets:
            targets.append(ip)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock.bind(("0.0.0.0", 0))
        except OSError:
            pass
        sock.settimeout(0.05)
        deadline = time.time() + timeout
        last_bcast = 0.0
        last_sweep = 0.0
        while time.time() < deadline:
            now = time.time()
            if now - last_bcast >= 0.8:
                last_bcast = now
                for bcast in broadcasts:
                    try:
                        sock.sendto(b"TGOS-DISCOVER", (bcast, DISCOVER_PORT))
                    except OSError:
                        pass
            if now - last_sweep >= 1.5:
                last_sweep = now
                for ip in targets:
                    try:
                        sock.sendto(b"TGOS-DISCOVER", (ip, DISCOVER_PORT))
                    except OSError:
                        pass
            drain_until = time.time() + 0.15
            while time.time() < drain_until and time.time() < deadline:
                try:
                    data, addr = sock.recvfrom(2048)
                except socket.timeout:
                    continue
                except OSError:
                    break
                try:
                    info = json.loads(data.decode("utf-8", "ignore"))
                except Exception:
                    continue
                if not isinstance(info, dict) or info.get("tgos") != 1:
                    continue
                ip = addr[0]
                info["ip"] = ip
                info.setdefault("port", BIND_PORT)
                devices[ip] = info
    finally:
        sock.close()
    known = _load()
    changed = False
    for ip, info in devices.items():
        rec = known.get(ip) or {}
        info["known"] = bool(rec.get("key"))
        info["key_ok"] = bool(rec.get("key") and info.get("key_id") and rec.get("key_id") == info.get("key_id"))
        # 设备自述可能更新（新增/改名按钮）：扫描到就写回绑定记录，稍后 sync_home 会刷新设备面板
        prof = info.get("profile")
        if rec.get("key") and isinstance(prof, dict) and rec.get("profile") != prof:
            rec["profile"] = prof
            known[ip] = rec
            changed = True
    if changed:
        _save(known)
    return sorted(devices.values(), key=lambda d: d.get("ip", ""))


def join(ip, timeout=3.0):
    """发送入职通知，返回设备回传的真实地址（ip/port/name/kind）。"""
    nonce = secrets.token_hex(4)
    payload = json.dumps({"tg_join": 1, "pc": _NAME, "nonce": nonce}).encode("utf-8")
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.settimeout(0.5)
        deadline = time.time() + timeout
        while time.time() < deadline:
            sock.sendto(payload, (ip, DISCOVER_PORT))
            try:
                data, addr = sock.recvfrom(2048)
            except socket.timeout:
                continue
            try:
                ack = json.loads(data.decode("utf-8", "ignore"))
            except Exception:
                continue
            if isinstance(ack, dict) and ack.get("tg_join_ack") == 1:
                if ack.get("nonce") not in ("", None, nonce):
                    continue
                ack.setdefault("ip", addr[0])
                ack.setdefault("port", BIND_PORT)
                return ack
    finally:
        sock.close()
    return None


def info(ip):
    """设备 /info（绑定端口）。"""
    try:
        return _http("GET", "http://%s:%d/info" % (ip, BIND_PORT), timeout=4)
    except Exception:
        return None


def _local_ip_for(peer):
    """本机连向 peer 时使用的源 IP。"""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect((peer, 9))
            return s.getsockname()[0]
        finally:
            s.close()
    except Exception:
        return ""


def _pc_bridge_for(peer):
    """给设备下发的电脑桥接地址（5001）与密钥：设备的 pc_delegate 传话要用。"""
    ip = _local_ip_for(peer)
    if not ip:
        ifs = _local_interfaces()
        ip = ifs[0][0] if ifs else ""
    try:
        from config_manager import load_config
        key = str(load_config().get("bridge_api_key") or "")
    except Exception:
        key = ""
    return (("http://%s:5001" % ip) if ip else ""), key


def bind(ip, key=None):
    """发送永久密钥并落盘，返回 (ok, 结果或错误)。"""
    key = key or secrets.token_hex(32)
    pc_url, pc_key = _pc_bridge_for(ip)
    try:
        r = _http("POST", "http://%s:%d/bind" % (ip, BIND_PORT),
                  {"key": key, "pc": _NAME, "pc_url": pc_url, "pc_key": pc_key})
    except Exception as exc:
        return False, "设备未响应: %s" % str(exc)[:80]
    if not r.get("ok"):
        return False, "设备拒绝绑定: %s" % str(r)[:80]
    key_id = r.get("key_id") or ""
    known = _load()
    rec = known.get(ip) or {}
    rec.update({
        "ip": ip,
        "name": r.get("name") or rec.get("name") or ip,
        "key": key,
        "key_id": key_id,
        "port": BIND_PORT,
        "bound_at": time.time(),
    })
    # 设备在 bind 响应里主动上报自己的控制定义（profile）；旧固件没有则从 /info 补拉
    prof = r.get("profile")
    if not isinstance(prof, dict):
        ident = info(ip)
        if isinstance(ident, dict):
            prof = ident.get("profile")
    if isinstance(prof, dict):
        rec["profile"] = prof
    known[ip] = rec
    _save(known)
    try:
        sync_home()          # 绑定后立刻出现在 TG Home 设备面板
    except Exception:
        pass
    return True, {"ip": ip, "name": rec["name"], "key_id": key_id}


def unbind(ip):
    try:
        _http("POST", "http://%s:%d/unbind" % (ip, BIND_PORT), {}, timeout=4)
    except Exception:
        pass
    known = _load()
    known.pop(ip, None)
    _save(known)
    try:
        sync_home()          # 解绑后从 TG Home 设备面板移除
    except Exception:
        pass
    return True


def devices(check_online=True):
    """已绑定设备列表；check_online 时逐个查 /id 并校验 key_id。"""
    known = _load()
    if not known:
        return []

    def probe(ip):
        try:
            return ip, _http("GET", "http://%s/id" % ip, timeout=4)
        except Exception:
            return ip, None

    idents = {}
    if check_online:
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=min(8, len(known))) as pool:
            for ip, ident in pool.map(probe, list(known.keys())):
                idents[ip] = ident

    out = []
    for ip, rec in known.items():
        item = dict(rec)
        item.pop("key", None)          # 密钥不出电脑
        ident = idents.get(ip)
        item["online"] = ident is not None or not check_online
        item["key_ok"] = bool(ident and ident.get("key_id") and ident.get("key_id") == rec.get("key_id"))
        if ident:
            item["name"] = ident.get("name") or item.get("name")
            item["kind"] = ident.get("kind") or item.get("kind")
            item["fw"] = ident.get("fw") or item.get("fw")
        out.append(item)
    try:
        sync_home()
    except Exception:
        pass
    return sorted(out, key=lambda d: d.get("name") or d.get("ip", ""))


def sync_home():
    """把已绑定的 TGOS 设备同步进 TG Home 设备表（IOT_manager / devices.json）：
    让它们像手动注册的设备一样出现在设备面板；device_type 与按钮(预设)全部来自设备在配对时
    主动上报的 profile；控制通过 protocol="tgos" 走 tgos_hub.command(ip, cmd)。"""
    try:
        from IOT_manager import iot_manager
    except Exception:
        return False
    known = _load()
    changed = False
    want = {}
    for ip, rec in known.items():
        prof = rec.get("profile") if isinstance(rec.get("profile"), dict) else {}
        if not prof:
            # 旧绑定记录没有 profile：向设备 /info 补拉（设备主动上报的控制定义）
            try:
                ident = info(ip)
                if isinstance(ident, dict) and isinstance(ident.get("profile"), dict):
                    prof = ident["profile"]
                    rec["profile"] = prof
                    changed = True
            except Exception:
                pass
        dtype = str(prof.get("device_type") or "complex").lower()
        if dtype not in ("bool", "complex"):
            dtype = "complex"
        controls = prof.get("controls") if isinstance(prof.get("controls"), list) else []
        presets = []
        for c in controls:
            if not isinstance(c, dict):
                continue
            cmd = str(c.get("cmd") or c.get("msg") or "").strip()
            name = str(c.get("name") or cmd).strip()
            if cmd:
                presets.append({"name": name or cmd, "msg": cmd})
        on_msg = str(prof.get("on_msg") or "on")
        off_msg = str(prof.get("off_msg") or "off")
        dev_name = str(rec.get("home_name") or rec.get("name") or ip).strip() or ip
        cur = iot_manager.get_device(dev_name)
        if cur is not None and getattr(cur, "protocol", "") != "tgos":
            dev_name = "%s-%s" % (dev_name, ip)     # 避免覆盖用户手动注册的同名设备
        if rec.get("home_name") != dev_name:
            rec["home_name"] = dev_name
            changed = True
        notes = ("TGOS 自动注册设备（由设备配对时上报）\n"
                 "IP: %s\nkey_id: %s\n类型: %s\n控制项: %s" % (
                     ip, rec.get("key_id", ""), dtype,
                     "、".join(p["name"] for p in presets) if presets else "(无)"))
        want[dev_name] = {
            "name": dev_name,
            "device_type": dtype,
            "protocol": "tgos",
            "params": {"ip": ip, "port": 80},
            "on_msg": on_msg,
            "off_msg": off_msg,
            "presets": presets,
            "icon": "",
            "notes": notes,
        }
    for name, data in want.items():
        cur = iot_manager.get_device(name)
        try:
            if cur is None:
                iot_manager.add_device(data)
            else:
                iot_manager.update_device(name, {
                    "device_type": data["device_type"],
                    "protocol": "tgos",
                    "params": data["params"],
                    "on_msg": data["on_msg"],
                    "off_msg": data["off_msg"],
                    "presets": data["presets"],
                    "notes": data["notes"],
                })
        except Exception:
            pass
    # 清理已经解绑/不在绑定表里的 TGOS 自动设备
    for name, dev in list(iot_manager.devices.items()):
        if getattr(dev, "protocol", "") == "tgos" and name not in want:
            try:
                iot_manager.remove_device(name)
            except Exception:
                pass
    if changed:
        _save(known)
    return True


def accept(ip):
    """开机对暗号：key_id 匹配则回 tg_accept，设备随后安静下来。"""
    known = _load()
    rec = known.get(ip)
    if not rec:
        return False
    payload = json.dumps({"tg_accept": 1, "pc": _NAME, "key_id": rec.get("key_id")}).encode("utf-8")
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.sendto(payload, (ip, DISCOVER_PORT))
        return True
    except Exception:
        return False
    finally:
        sock.close()


def state(ip):
    try:
        return _http("GET", "http://%s/state" % ip, timeout=3)
    except Exception as exc:
        return {"error": str(exc)[:80]}


def command(ip, cmd):
    try:
        return _http("GET", "http://%s/cmd?cmd=%s" % (ip, urllib.parse.quote(str(cmd), safe="=,+-_.")), timeout=3)
    except Exception as exc:
        return {"ok": 0, "error": str(exc)[:80]}

