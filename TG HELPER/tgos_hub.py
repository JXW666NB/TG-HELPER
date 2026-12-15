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
import urllib.error

DISCOVER_PORT = 9999
BIND_PORT = 1225
STORE = os.path.join(os.path.expanduser("~"), ".tgh_tgos.json")
# 非 TGOS 设备挂在网关文件夹里的归属表（仅 TG Home 分组/展示；N1 不参与执行）
GATEWAY_GROUPS = os.path.join(os.path.expanduser("~"), ".tgh_gateway_groups.json")
MOVED_STORE = os.path.join(os.path.expanduser("~"), ".tgh_moved_devices.json")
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


def _load_groups():
    try:
        with open(GATEWAY_GROUPS, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def _save_groups(data):
    try:
        with open(GATEWAY_GROUPS, "w", encoding="utf-8") as fh:
            json.dump(data, fh, ensure_ascii=False, indent=2)
        return True
    except Exception:
        return False


def _clean_groups(groups):
    out = {}
    for gw, names in (groups or {}).items():
        if not isinstance(names, list):
            continue
        seen = []
        for n in names:
            n = str(n).strip()
            if n and n not in seen:
                seen.append(n)
        if seen:
            out[str(gw)] = seen
    return out


def _load_moved():
    try:
        with open(MOVED_STORE, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def _save_moved(data):
    try:
        with open(MOVED_STORE, "w", encoding="utf-8") as fh:
            json.dump(data, fh, ensure_ascii=False, indent=2)
        return True
    except Exception:
        return False


def _moved_save(name, devdict):
    """迁移到 N1 的非 TGOS 设备在 TGH 留一份完整配置（备注/图标/原 id 等），移回时还原。"""
    data = _load_moved()
    data[str(name)] = devdict
    _save_moved(data)


def _moved_get(name):
    d = _load_moved().get(str(name))
    return d if isinstance(d, dict) else None


def _moved_del(name):
    data = _load_moved()
    if str(name) in data:
        data.pop(str(name), None)
        _save_moved(data)


# ------------------------------------------------------------------ 网络

def _http(method, url, body=None, timeout=_TIMEOUT):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with _OPENER.open(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", "ignore")
    except urllib.error.HTTPError as exc:
        # 设备/网关卡用 4xx/5xx 返回 JSON 错误（如 ok:0 + error）；保留真实错误信息
        try:
            raw = exc.read().decode("utf-8", "ignore")
        except Exception:
            raw = ""
        try:
            parsed = json.loads(raw) if raw.strip().startswith("{") else None
        except Exception:
            parsed = None
        if isinstance(parsed, dict):
            parsed.setdefault("ok", 0)
            return parsed
        raise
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
    if r.get("kind"):
        rec["kind"] = r.get("kind")
    if r.get("fw"):
        rec["fw"] = r.get("fw")
    if not rec.get("kind"):
        ident = info(ip)
        if isinstance(ident, dict):
            rec["kind"] = ident.get("kind") or ""
            rec["fw"] = ident.get("fw") or rec.get("fw") or ""
            if isinstance(ident.get("profile"), dict) and not rec.get("profile"):
                rec["profile"] = ident["profile"]
    known[ip] = rec
    _save(known)
    try:
        sync_home()          # 绑定后立刻出现在 TG Home 设备面板
    except Exception:
        pass
    return True, {"ip": ip, "name": rec["name"], "key_id": key_id, "kind": rec.get("kind") or ""}


def unbind(ip):
    try:
        _http("POST", "http://%s:%d/unbind" % (ip, BIND_PORT), {}, timeout=4)
    except Exception:
        pass
    known = _load()
    known.pop(ip, None)
    _save(known)
    try:
        gateway_drop_gateway(ip)   # 网关解绑时清掉它的非 TGOS 归属分组
    except Exception:
        pass
    try:
        sync_home()          # 解绑后从 TG Home 设备面板移除
    except Exception:
        pass
    return True


def _probe_ident(ip):
    try:
        return _http("GET", "http://%s/id" % ip, timeout=4)
    except Exception:
        return None


def _kind_of(rec, ident=None):
    k = (ident or {}).get("kind") or (rec or {}).get("kind") or ""
    return str(k).strip().lower()


def gateway_devices(ip):
    """向网关（N1）拉取旗下设备列表；失败返回 None（区别于空列表）。"""
    try:
        r = _http("GET", "http://%s/gateway/devices" % ip, timeout=5)
    except Exception:
        return None
    if not isinstance(r, dict) or not r.get("ok"):
        return None
    devs = r.get("devices")
    return devs if isinstance(devs, list) else []


def gateways(check_online=True):
    """已绑定的网关列表；每条带 children 与 children_count。"""
    return [d for d in devices(check_online=check_online) if d.get("kind") == "gateway"]


def _child_profile(child):
    """子设备自述 profile：网关返回的 profile 优先（通用 JSON 设备没有 /info），否则读 /info。"""
    prof = (child or {}).get("profile")
    if isinstance(prof, dict):
        return prof
    ip = str((child or {}).get("ip") or "").strip()
    if not ip:
        return {}
    try:
        ident = info(ip)
    except Exception:
        ident = None
    if isinstance(ident, dict) and isinstance(ident.get("profile"), dict):
        return ident["profile"]
    return {}


def _scan_announces(timeout=1.0):
    """听 UDP 9999 的 TGOS 公告，返回 {ip: announce}；用于按键值指纹跟随 DHCP 新 IP。"""
    out = {}
    sock = None
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.settimeout(0.25)
        for bcast in ("255.255.255.255",):
            try:
                sock.sendto(b"TGOS-DISCOVER", (bcast, DISCOVER_PORT))
            except Exception:
                pass
        end = time.time() + max(0.2, timeout)
        while time.time() < end:
            try:
                data, addr = sock.recvfrom(2048)
            except socket.timeout:
                break
            try:
                a = json.loads(data.decode("utf-8", "ignore"))
            except Exception:
                continue
            if isinstance(a, dict) and a.get("tgos") == 1:
                out[addr[0]] = a
    except Exception:
        pass
    finally:
        if sock is not None:
            try:
                sock.close()
            except Exception:
                pass
    return out


def _accept_if_known(rec, ident):
    """开机对暗号：/id 里的 key_id 匹配绑定记录时回 tg_accept，让设备安静下来。"""
    key_id = (ident or {}).get("key_id")
    if key_id and rec.get("key_id") and key_id == rec.get("key_id"):
        try:
            accept(rec.get("ip") or "")
        except Exception:
            pass


def devices(check_online=True):
    """已绑定设备列表（含网关与其子设备）；check_online 时逐个查 /id 并校验 key_id。"""
    known = _load()
    if not known:
        return []

    idents = {}
    if check_online:
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=min(8, len(known))) as pool:
            for ip, ident in pool.map(lambda x: (x, _probe_ident(x)), list(known.keys())):
                idents[ip] = ident
        # 已知设备失联时（常见于热点重启后 DHCP 换 IP）：听公告，按 key_id 跟随新 IP 后重探一次
        missing = [ip for ip in list(known.keys()) if idents.get(ip) is None]
        if missing:
            ann = _scan_announces(1.0)
            moved = False
            if ann:
                for old_ip in missing:
                    rec = known.get(old_ip)
                    if not isinstance(rec, dict):
                        continue
                    kid = str(rec.get("key_id") or "")
                    if not kid:
                        continue
                    for aip, a in ann.items():
                        if aip == old_ip:
                            continue
                        if str(a.get("key_id") or "") == kid:
                            rec2 = dict(rec)
                            rec2["ip"] = aip
                            known.pop(old_ip, None)
                            known[aip] = rec2
                            idents.pop(old_ip, None)
                            moved = True
                            break
            if moved:
                _save(known)
                with ThreadPoolExecutor(max_workers=min(8, len(known))) as pool:
                    for ip, ident in pool.map(lambda x: (x, _probe_ident(x)), list(known.keys())):
                        idents[ip] = ident

    direct = []
    gateway_items = []
    child_items = []
    child_ips = set()
    child_names = set()
    for ip, rec in known.items():
        item = dict(rec)
        item.pop("key", None)          # 密钥不出电脑
        ident = idents.get(ip) if check_online else None
        kind = _kind_of(rec, ident)
        item["online"] = (ident is not None) if check_online else True
        item["key_ok"] = bool(ident and ident.get("key_id") and ident.get("key_id") == rec.get("key_id"))
        if ident:
            item["name"] = ident.get("name") or item.get("name")
            item["kind"] = ident.get("kind") or item.get("kind")
            item["fw"] = ident.get("fw") or item.get("fw")
        item["kind"] = kind or item.get("kind") or ""
        if check_online:
            _accept_if_known(rec, ident)
        if kind == "gateway":
            gw = item
            ch = gateway_devices(ip) if (not check_online or ident is not None) else None
            if ch is None:
                ch = []
            gw["children"] = ch
            gw["children_count"] = len(ch)
            gateway_items.append(gw)
            for c in ch:
                if not isinstance(c, dict):
                    continue
                ci = dict(c)
                ci["gateway_ip"] = ip
                ci["gateway_name"] = gw.get("name") or ip
                ci["via"] = "gateway"
                ci["key_ok"] = True
                child_items.append(ci)
                child_ips.add(str(ci.get("ip") or ""))
                child_names.add(str(ci.get("name") or ""))
        else:
            direct.append((ip, item))

    out = []
    for ip, item in direct:
        # 已被网关接管的旧直连记录不再重复列出
        if (ip and ip in child_ips) or (item.get("name") and item.get("name") in child_names):
            continue
        out.append(item)
    out.extend(child_items)
    out.extend(gateway_items)
    try:
        sync_home()
    except Exception:
        pass
    return sorted(out, key=lambda d: (0 if d.get("kind") == "gateway" else 1, d.get("name") or d.get("ip", "")))


def sync_home():
    """把已绑定的 TGOS 设备同步进 TG Home 设备表（IOT_manager / devices.json）。
    - 直连设备：按设备自述 profile 同步，控制走 tgos_hub.command(ip, cmd)。
    - 网关（N1）：只同步其子设备；控制按「设备名 + 指令」经 N1 /gateway/route 转发，
      PC 不保存子设备的 IP/端口/密钥（子设备 IP 仅在同步时临时用于读取 profile）。
    网关离线时保留上一次的子设备条目，避免设备面板闪没。"""
    try:
        from IOT_manager import iot_manager
    except Exception:
        return False
    known = _load()
    changed = False

    # 1) 探测每个绑定：网关先拉子设备
    kinds = {}
    gw_children = {}
    offline_gateways = set()
    for ip, rec in known.items():
        ident = _probe_ident(ip)
        kind = _kind_of(rec, ident)
        kinds[ip] = kind
        if ident and ident.get("kind") and rec.get("kind") != ident.get("kind"):
            rec["kind"] = ident.get("kind")
            changed = True
        if ident and ident.get("fw") and rec.get("fw") != ident.get("fw"):
            rec["fw"] = ident.get("fw")
            changed = True
        if kind == "gateway":
            ch = gateway_devices(ip)
            if ch is None:
                offline_gateways.add(ip)
                continue
            gw_children[ip] = {
                "name": (ident or {}).get("name") or rec.get("name") or ip,
                "children": ch,
            }

    child_names = set()
    child_ips = set()
    for gw_ip, g in gw_children.items():
        for c in g["children"]:
            if isinstance(c, dict):
                child_names.add(str(c.get("name") or ""))
                child_ips.add(str(c.get("ip") or ""))

    want = {}

    # 2) 网关子设备 -> TG Home 设备
    for gw_ip, g in gw_children.items():
        gw_name = g["name"]
        for c in g["children"]:
            if not isinstance(c, dict):
                continue
            cname = str(c.get("name") or "").strip() or str(c.get("ip") or "").strip()
            if not cname:
                continue
            cprof = _child_profile(c)
            dtype = str(cprof.get("device_type") or "complex").lower()
            if dtype not in ("bool", "complex"):
                dtype = "complex"
            controls = cprof.get("controls") if isinstance(cprof.get("controls"), list) else []
            presets = []
            for ctl in controls:
                if not isinstance(ctl, dict):
                    continue
                cmd = str(ctl.get("cmd") or ctl.get("msg") or "").strip()
                nm = str(ctl.get("name") or cmd).strip()
                if cmd:
                    presets.append({"name": nm or cmd, "msg": cmd})
            on_msg = str(cprof.get("on_msg") or "on")
            off_msg = str(cprof.get("off_msg") or "off")
            dev_name = cname
            cur = iot_manager.get_device(dev_name)
            if cur is not None and getattr(cur, "protocol", "") != "tgos":
                dev_name = "%s-%s" % (dev_name, gw_ip)     # 避免覆盖手动注册的同名设备
            notes = ("TGOS 自动注册设备（由网关 %s 接管）\n"
                     "设备: %s (%s)\n"
                     "网关: %s (%s)\n"
                     "控制经网关按名字转发；PC 不保存子设备 IP/端口/密钥。\n"
                     "控制项: %s" % (
                         gw_name, cname, c.get("kind") or "", gw_name, gw_ip,
                         "、".join(p["name"] for p in presets) if presets else "(无)"))
            want[dev_name] = {
                "name": dev_name,
                "device_type": dtype,
                "protocol": "tgos",
                "params": {
                    "ip": gw_ip, "port": 80, "via": "gateway",
                    "gateway_ip": gw_ip, "gateway_name": gw_name, "name": cname,
                },
                "on_msg": on_msg,
                "off_msg": off_msg,
                "presets": presets,
                "icon": "",
                "notes": notes,
            }

    # 3) 直连设备（非网关、且不在任何网关旗下）
    for ip, rec in known.items():
        if kinds.get(ip) == "gateway":
            continue
        if ip in child_ips or (rec.get("name") in child_names):
            continue
        prof = rec.get("profile") if isinstance(rec.get("profile"), dict) else {}
        if not prof:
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
            dev_name = "%s-%s" % (dev_name, ip)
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

    # 4) 应用 want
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

    # 5) 清理：不在 want 中的自动 tgos 设备移除；网关离线时保留其子设备
    preserve = set()
    for name, dev in list(iot_manager.devices.items()):
        if getattr(dev, "protocol", "") != "tgos" or name in want:
            continue
        params = dev.params if isinstance(dev.params, dict) else {}
        if params.get("via") == "gateway" and params.get("gateway_ip") in offline_gateways:
            preserve.add(name)
    for name, dev in list(iot_manager.devices.items()):
        if getattr(dev, "protocol", "") == "tgos" and name not in want and name not in preserve:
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


def state(ip, name=None, gateway_ip=None):
    """查询设备状态；gateway_ip+name 时经网关代理查询子设备。"""
    if gateway_ip and name:
        return gateway_state(gateway_ip, name)
    try:
        return _http("GET", "http://%s/state" % ip, timeout=3)
    except Exception as exc:
        return {"error": str(exc)[:80]}


def command(ip, cmd, name=None, gateway_ip=None):
    """控制设备；gateway_ip+name 时按名字经网关转发，否则直连 /cmd。"""
    if gateway_ip and name:
        return gateway_route(gateway_ip, name, cmd)
    try:
        return _http("GET", "http://%s/cmd?cmd=%s" % (ip, urllib.parse.quote(str(cmd), safe="=,+-_.")), timeout=3)
    except Exception as exc:
        return {"ok": 0, "error": str(exc)[:80]}


# ------------------------------ 网关（N1）动作 ------------------------------

def gateway_route(gateway_ip, name, cmd):
    """PC/AI 只发「设备名 + 指令」，由网关找到子设备并转发。"""
    try:
        return _http("POST", "http://%s/gateway/route" % gateway_ip,
                     {"name": name, "cmd": cmd}, timeout=8)
    except Exception as exc:
        return {"ok": 0, "error": str(exc)[:100]}


def gateway_state(gateway_ip, name):
    try:
        return _http("GET", "http://%s/gateway/state?name=%s" % (
            gateway_ip, urllib.parse.quote(str(name))), timeout=6)
    except Exception as exc:
        return {"error": str(exc)[:100]}


def gateway_refresh(gateway_ip):
    """重新向网关拉取子设备并同步到 TG Home；返回 (ok, 子设备列表或错误)。"""
    ch = gateway_devices(gateway_ip)
    if ch is None:
        return False, "网关未响应: %s" % gateway_ip
    try:
        sync_home()
    except Exception:
        pass
    return True, {"gateway_ip": gateway_ip, "devices": ch}


def gateway_adopt(gateway_ip, child_ip):
    """把扫描到的设备交给网关：网关自己 join+bind，密钥只存网关；PC 删除该设备的直连记录。"""
    try:
        r = _http("POST", "http://%s/gateway/adopt" % gateway_ip,
                  {"ip": child_ip}, timeout=25)
    except Exception as exc:
        return False, "网关未响应: %s" % str(exc)[:100]
    if not isinstance(r, dict) or not r.get("ok"):
        return False, "网关接管失败: %s" % str(r)[:160]
    known = _load()
    removed = []
    name = str(r.get("name") or "")
    for k in list(known.keys()):
        if k == gateway_ip:
            continue
        rec = known.get(k) or {}
        if k == child_ip or (name and rec.get("name") == name):
            removed.append(k)
            known.pop(k, None)
    if removed:
        _save(known)
    try:
        sync_home()
    except Exception:
        pass
    return True, r


def gateway_remove(gateway_ip, name):
    """让网关忘掉一个子设备；同时从 TG Home 设备表移除。"""
    # 通用 JSON 设备：移出必须取回原 JSON 恢复本地设备，不能只删 N1 条目
    ch = gateway_devices(gateway_ip)
    if ch is not None:
        for c in ch:
            if isinstance(c, dict) and str(c.get("name") or "") == name and (c.get("generic") or c.get("protocol")):
                return gateway_release(gateway_ip, name)
    try:
        r = _http("POST", "http://%s/gateway/remove" % gateway_ip,
                  {"name": name}, timeout=8)
    except Exception as exc:
        return False, "网关未响应: %s" % str(exc)[:100]
    if not isinstance(r, dict) or not r.get("ok"):
        return False, "网关移除失败: %s" % str(r)[:160]
    try:
        sync_home()
    except Exception:
        pass
    return True, r


def _device_exec_config(dev):
    """把 TGH 设备整理成交给 N1 的 JSON 表（执行相关字段；备注/图标留 TGH 备份）。"""
    presets = []
    for p in (getattr(dev, "presets", None) or []):
        if not isinstance(p, dict):
            continue
        nm = str(p.get("name") or "").strip()
        msg = str(p.get("msg") or "")
        if not nm:
            continue
        item = {"name": nm, "msg": msg}
        if "index" in p:
            item["index"] = p.get("index")
        presets.append(item)
    return {
        "name": str(getattr(dev, "name", "") or ""),
        "device_type": str(getattr(dev, "device_type", "complex") or "complex"),
        "protocol": str(getattr(dev, "protocol", "") or ""),
        "params": getattr(dev, "params", {}) or {},
        "on_msg": str(getattr(dev, "on_msg", "ON") or "ON"),
        "off_msg": str(getattr(dev, "off_msg", "OFF") or "OFF"),
        "presets": presets,
    }


def gateway_attach(gateway_ip, name):
    """把非 TGOS 设备真正迁到 N1：N1 保存整张设备 JSON 表并负责执行；成功后删除 TGH 本地设备。
    N1 能直接发的协议（UDP/TCP）由 N1 发；serial/MQTT 由 N1 回调 TGH 代发。
    返回 (ok, dict 或错误字符串)。"""
    from IOT_manager import iot_manager
    gateway_ip = str(gateway_ip or "").strip()
    name = str(name or "").strip()
    if not gateway_ip or not name:
        return False, "缺少 gateway_ip 或 name"
    known = _load()
    if gateway_ip not in known:
        return False, "网关未绑定: %s" % gateway_ip
    dev = iot_manager.get_device(name)
    if dev is None:
        return False, "本地设备不存在: %s" % name
    if getattr(dev, "protocol", "") == "tgos":
        return False, "TGOS 设备请用 adopt 交给网关"
    cfg = _device_exec_config(dev)
    pc_url, pc_key = _pc_bridge_for(gateway_ip)
    payload = dict(cfg)
    payload["pc_url"] = pc_url
    payload["pc_key"] = pc_key
    try:
        r = _http("POST", "http://%s/gateway/register" % gateway_ip, payload, timeout=12)
    except Exception as exc:
        return False, "网关未响应: %s" % str(exc)[:100]
    if not isinstance(r, dict) or not r.get("ok"):
        return False, "N1 拒绝迁移: %s" % str(r)[:160]
    # N1 已保存配置；保存 TGH 完整配置（备注/图标/原 id），然后删除本地设备
    full = dev.to_dict() if hasattr(dev, "to_dict") else None
    if not isinstance(full, dict):
        full = dict(cfg)
        full.update({"icon": getattr(dev, "icon", ""), "notes": getattr(dev, "notes", "")})
    _moved_save(name, full)
    if not iot_manager.remove_device(name):
        _moved_del(name)
        try:
            _http("POST", "http://%s/gateway/remove" % gateway_ip, {"name": name}, timeout=8)
        except Exception:
            pass
        return False, "删除本地设备失败，已撤销迁移"
    try:
        sync_home()
    except Exception:
        pass
    return True, {
        "gateway_ip": gateway_ip,
        "name": name,
        "protocol": cfg.get("protocol"),
        "managed": "n1",
        "json": True,
    }


def _release_json_device(gateway_ip, name):
    """把 N1 里的通用 JSON 设备移回 TGH：N1 删除并返回原 JSON → TGH 恢复本地设备。"""
    from IOT_manager import iot_manager
    try:
        r = _http("POST", "http://%s/gateway/remove" % gateway_ip,
                  {"name": name}, timeout=12)
    except Exception as exc:
        return False, "网关未响应: %s" % str(exc)[:100]
    if not isinstance(r, dict) or not r.get("ok"):
        return False, "N1 移出失败: %s" % str(r)[:160]
    backup = _moved_get(name) or {}
    cfg = r.get("config")
    if not isinstance(cfg, dict):
        cfg = dict(backup)
    proto = str(cfg.get("protocol") or "").strip()
    if not proto:
        return False, "N1 没有返回设备配置，无法恢复本地设备"
    data = {
        "id": backup.get("id"),
        "name": str(cfg.get("name") or name),
        "device_type": str(cfg.get("device_type") or backup.get("device_type") or "complex"),
        "protocol": proto,
        "params": cfg.get("params") if isinstance(cfg.get("params"), dict) else {},
        "icon": str(backup.get("icon") or ""),
        "on_msg": str(cfg.get("on_msg") or "ON"),
        "off_msg": str(cfg.get("off_msg") or "OFF"),
        "presets": cfg.get("presets") if isinstance(cfg.get("presets"), list) else [],
        "notes": str(backup.get("notes") or ""),
    }
    # 先移除 N1 子设备在 TG Home 的 tgos 条目，再恢复成本地设备
    cur = iot_manager.get_device(name)
    if cur is not None:
        iot_manager.remove_device(name)
    if not iot_manager.add_device(data):
        try:
            payload = {"name": data["name"], "device_type": data["device_type"], "protocol": data["protocol"],
                       "params": data["params"], "on_msg": data["on_msg"], "off_msg": data["off_msg"],
                       "presets": data["presets"]}
            pc_url, pc_key = _pc_bridge_for(gateway_ip)
            payload["pc_url"] = pc_url
            payload["pc_key"] = pc_key
            _http("POST", "http://%s/gateway/register" % gateway_ip, payload, timeout=10)
        except Exception:
            pass
        return False, "恢复本地设备失败（已尽量放回 N1）"
    try:
        sync_home()
    except Exception:
        pass
    _moved_del(name)
    return True, {
        "gateway_ip": gateway_ip,
        "name": name,
        "protocol": proto,
        "restored": True,
        "json": True,
    }


def gateway_release(gateway_ip, name):
    """把 N1 里的设备移回电脑（TG Home 文件夹拖出）：
    - TGOS 子设备：N1 /gateway/remove 后电脑 join+bind（密钥改由电脑保管）；
    - 非 TGOS JSON 设备：N1 删除并返回原 JSON，TGH 恢复本地设备（N1 不再保留）。"""
    ch = gateway_devices(gateway_ip)
    if ch is None:
        return False, "网关未响应: %s" % gateway_ip
    child = None
    for c in ch:
        if isinstance(c, dict) and str(c.get("name") or "") == name:
            child = c
            break
    if child is None:
        return False, "网关 %s 下没有设备「%s」" % (gateway_ip, name)
    if child.get("generic") or child.get("protocol"):
        return _release_json_device(gateway_ip, name)
    child_ip = str(child.get("ip") or "").strip()
    if not child_ip:
        return False, "子设备「%s」缺少 IP，无法改为电脑直连" % name

    # TGOS 子设备：1) 网关摘除（N1 会调子设备 /unbind）
    try:
        r = _http("POST", "http://%s/gateway/remove" % gateway_ip,
                  {"name": name}, timeout=8)
    except Exception as exc:
        return False, "网关未响应: %s" % str(exc)[:100]
    if not isinstance(r, dict) or not r.get("ok"):
        return False, "网关移除失败: %s" % str(r)[:160]

    # 2) 电脑直接绑定（给子设备一点 /unbind 后的恢复时间；join 失败仍尝试 bind）
    time.sleep(0.35)
    joined = join(child_ip, timeout=2.0)
    if joined is None:
        joined = join(child_ip, timeout=2.0)
    ok, res = bind(child_ip)
    if not ok:
        try:
            ra_ok, _ra = gateway_adopt(gateway_ip, child_ip)
        except Exception:
            ra_ok = False
        if ra_ok:
            return False, "电脑绑定失败（%s），已放回网关 %s" % (str(res)[:80], gateway_ip)
        return False, ("已从网关移出，但电脑绑定失败（%s）；设备现在未绑定，"
                       "请到「设备 → 添加设备 → 自动扫描」重新绑定") % str(res)[:80]

    try:
        sync_home()
    except Exception:
        pass
    return True, {
        "gateway_ip": gateway_ip,
        "name": name,
        "ip": child_ip,
        "home_name": (res.get("name") if isinstance(res, dict) else "") or name,
        "joined": bool(joined),
    }


def gateway_detach(gateway_ip, name):
    """兼容旧接口：等价于 gateway_release（设备移出 N1 文件夹）。"""
    return gateway_release(gateway_ip, name)


def gateway_groups():
    """旧版逻辑分组已废弃（现在非 TGOS 设备会真正迁入 N1）；保留空实现兼容旧调用。"""
    return {}


def gateway_forget_device(name):
    return None


def gateway_rename_device(old, new):
    return None


def gateway_drop_gateway(gateway_ip):
    return None
