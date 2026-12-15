#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
TG Home API Server - 独立运行，提供物联网设备控制和工具接口
默认地址: http://127.0.0.1:5000
使用前请确保 TG Helper 的主程序未同时占用 IOT_manager 单例（可单独运行，不冲突）
"""

import json
import os
import sys
import threading
import time
from functools import wraps

# 添加当前目录到路径，以便导入项目模块
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# 导入所需模块
from IOT_manager import iot_manager
from tools import Tools
from memory import Memory
from config import config
import uuid

# 尝试导入 Flask，若失败则自动安装
try:
    from flask import Flask, request, jsonify
except ImportError:
    import subprocess
    subprocess.check_call([sys.executable, "-m", "pip", "install", "flask"])
    from flask import Flask, request, jsonify

# ==================== 初始化 ====================
app = Flask(__name__)
# Answer in raw UTF-8. With the default escape form every Chinese character came back as a \uXXXX
# sequence, and the glasses, which print the bytes they receive, showed that escape instead of the sentence.
app.json.ensure_ascii = False

# 初始化 Tools（需要 memory 和 config）
# 手机桥接没有交互确认框：需要确认的危险操作默认拒绝；
# 用户在 Web 安全设置里关闭该工具的“危险操作确认”后才会放行。
memory = Memory(config.memory_dir)
tools = Tools(memory, confirm_callback=lambda msg: False, output_callback=print, task_scheduler=None, gui=None)

# 可选：API 密钥认证（从环境变量或配置文件读取）
API_KEY = os.environ.get("TG_API_KEY", "")  # 设置 TG_API_KEY 环境变量可启用认证
# 配对验证码（GUI 一键桥接时生成，手机输码免扫码）
BRIDGE_CODE = os.environ.get("TG_BRIDGE_CODE", "")

def require_api_key(f):
    @wraps(f)
    def decorated(*args, **kwargs):
        if API_KEY:
            provided = request.headers.get("X-API-Key") or request.args.get("api_key")
            if provided != API_KEY:
                return jsonify({"error": "Unauthorized", "message": "Invalid or missing API key"}), 401
        return f(*args, **kwargs)
    return decorated

# ==================== CORS（局域网跨端访问） ====================
@app.after_request
def add_cors_headers(response):
    response.headers["Access-Control-Allow-Origin"] = "*"
    response.headers["Access-Control-Allow-Methods"] = "GET, POST, PUT, DELETE, OPTIONS"
    response.headers["Access-Control-Allow-Headers"] = "Content-Type, X-API-Key"
    response.headers["Access-Control-Max-Age"] = "86400"
    return response

@app.route("/", methods=["OPTIONS"])
@app.route("/<path:path>", methods=["OPTIONS"])
def cors_preflight(path=""):
    return "", 204

# ==================== 通用响应格式 ====================
def make_response(success, data=None, error=None):
    return jsonify({
        "success": success,
        "data": data,
        "error": error
    })

# ==================== 已连接设备跟踪（GUI 展示） ====================
_devices = {}
_devices_lock = threading.Lock()
_DEVICE_TTL = 600  # 10 分钟未活跃视为离线

def _track_device_request():
    """记录通过鉴权的客户端（排除本机 GUI 查询）"""
    try:
        ip = request.remote_addr or "?"
        if ip.startswith("127.") or ip == "::1":
            # 排除本机回环（GUI 定时查询 /api/bridge/devices 走 127.0.0.1）
            return
        name = request.headers.get("X-Device-Name", "").strip()
        # The glasses announce themselves with X-Device-Kind: glasses. Without keeping that, every LAN client was
        # filed as a phone, and the glasses showed up in the client table under the wrong kind.
        kind = request.headers.get("X-Device-Kind", "").strip().lower()
        if kind not in ("glasses", "phone"):
            kind = ""
        now = time.time()
        with _devices_lock:
            d = _devices.get(ip)
            if d:
                # 无设备名的请求（如调试/其他工具）不覆盖已有设备名
                if name:
                    d["name"] = name
                if kind:
                    d["kind"] = kind
                d["last_seen"] = now
                d["count"] = d.get("count", 0) + 1
            else:
                _devices[ip] = {"name": name or "未知设备", "kind": kind or "phone", "last_seen": now, "count": 1}
    except Exception:
        pass

def _cleanup_devices():
    now = time.time()
    for ip in list(_devices):
        if now - _devices[ip]["last_seen"] > _DEVICE_TTL:
            del _devices[ip]

@app.before_request
def _before_request():
    _track_device_request()

# 手机中继的眼镜状态：眼镜上输验证码不方便，所以由已经连上眼镜的手机把状态报给电脑。
# 键是眼镜名，值是 {"name","online","page","app","pending","at"}，超过 RELAY_TTL_S 未刷新即视为离线。
_relay_glasses = {}
_relay_lock = threading.Lock()
RELAY_TTL_S = 25.0


@app.route("/api/clients/relay", methods=["POST"])
def api_clients_relay():
    """手机把自己管理的眼镜状态报给电脑（手机 → 眼镜走 BLE，手机 → 电脑走本接口）。"""
    from flask import request
    data = request.get_json(silent=True) or {}
    g = data.get("glasses") or {}
    name = str(g.get("name") or "").strip()
    if not name:
        return make_response(False, error="缺少 glasses.name")
    now = time.time()
    with _relay_lock:
        _relay_glasses[name] = {
            "name": name,
            "online": bool(g.get("online", True)),
            "page": str(g.get("page") or ""),
            "app": str(g.get("app") or ""),
            "pending": int(g.get("pending") or 0),
            "firmware": str(g.get("firmware") or ""),
            "at": now,
        }
        # 清理长期没刷新的中继条目
        for k in [k for k, v in _relay_glasses.items() if now - v["at"] > RELAY_TTL_S]:
            del _relay_glasses[k]
    return make_response(True, {"name": name, "relayed": True})




# ---------------------------------------------------------------- LAN discovery
#
# Neither the phone nor the glasses should be configured with an address: both announce themselves on the broadcast
# address and the computer answers, so whichever side starts first is found. The same listener keeps the client table
# fresh from the announcements themselves, which is what makes "is the glasses or the phone online" answerable even
# when the device is not polling the HTTP API.

import socket
import threading

_UDP_PORT = 9999
_UDP_MAGIC = "TGH-DISCOVER"
_udp_started = False


def _udp_device_note(payload, addr):
    try:
        info = json.loads(payload)
    except Exception:
        return False
    if not isinstance(info, dict):
        return False
    kind = str(info.get("kind") or "").strip().lower()
    if kind not in ("phone", "glasses", "pc", "lamp", "gateway"):
        return False
    name = str(info.get("name") or "").strip() or addr[0]
    ip = addr[0]
    if ip.startswith("127."):
        return True
    now = time.time()
    with _devices_lock:
        d = _devices.get(ip)
        if d is None:
            d = {"name": name, "kind": kind, "last_seen": now, "count": 1}
            _devices[ip] = d
        d["name"] = name
        d["kind"] = kind
        d["last_seen"] = now
        d["udp"] = True
        if info.get("port"):
            d["port"] = int(info["port"])
    return True


def _local_ip_for(peer):
    """本机连向 peer 时使用的源 IP（广播发现应答里 api 地址必须是电脑自己的 IP）。"""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect((peer, 9))
            return s.getsockname()[0]
        finally:
            s.close()
    except Exception:
        return ""


def _udp_loop():
    global _udp_started
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.bind(("0.0.0.0", _UDP_PORT))
    except Exception as exc:
        print(f"[discovery] UDP {_UDP_PORT} 绑定失败: {exc}")
        return
    _udp_started = True
    print(f"[discovery] UDP {_UDP_PORT} 监听中（广播发现）")
    while True:
        try:
            data, addr = sock.recvfrom(1024)
        except Exception:
            continue
        text = data.decode("utf-8", "replace").strip()
        if not text:
            continue
        if text.startswith(_UDP_MAGIC) or text.startswith("TGOS-DISCOVER"):
            reply = json.dumps({
                "tgh": 1, "kind": "pc", "name": socket.gethostname(),
                "port": 5001, "api": "http://%s:5001" % (_local_ip_for(addr[0]) or "127.0.0.1"),
            }).encode("utf-8")
            try:
                sock.sendto(reply, addr)
            except Exception:
                pass
            continue
        _udp_device_note(text, addr)


def _udp_discovery_start():
    if _udp_started or getattr(_udp_discovery_start, "_thread", None) is not None:
        return
    t = threading.Thread(target=_udp_loop, daemon=True)
    _udp_discovery_start._thread = t
    t.start()




def _merge_discovered(clients, known_names):
    """Add devices that announced themselves over UDP but are not in the client table yet.

    Broadcast discovery runs in its own process (lan_discovery.py) and writes what it hears to a small file, because
    the glasses and the phone should not need the computer's address to show up here. Entries already present by name
    are left alone: a polling device carries fresher detail than an announcement.
    """
    try:
        import os
        path = os.path.join(os.path.expanduser("~"), ".tgh_devices.json")
        if not os.path.exists(path):
            return
        with open(path, "r", encoding="utf-8") as fh:
            devices = json.load(fh)
    except Exception:
        return
    now = time.time()
    for ip, d in devices.items():
        try:
            kind = str(d.get("kind") or "").strip().lower()
            if kind not in ("phone", "glasses", "tablet", "pc"):
                continue
            name = str(d.get("name") or ip)
            if name in known_names or ip in known_names:
                continue
            age = now - float(d.get("last_seen") or 0)
            clients.append({
                "id": name,
                "kind": "phone" if kind in ("phone", "tablet") else kind,
                "name": name,
                "online": age < 90,
                "ip": ip,
                "last_seen": d.get("last_seen"),
                "idle_s": round(age, 1),
                "pending": 0,
                "battery": None,
                "page": "",
                "app": "",
                "firmware": "",
                "discovered": True,
                "capabilities": ["notify", "task"],
            })
            known_names.add(name)
        except Exception:
            continue


@app.route("/api/clients", methods=["GET"])
def api_clients():
    """统一客户端视图：手机与眼镜是同一层级的 TGH 客户端，用同一套协议接入。

    手机通过 /api/agent/* 派任务并在请求头带 X-Device-Name，由 _devices 隐式登记；
    眼镜在此基础上还会发 /api/glasses/heartbeat，因此额外带电量、页面、待取消息数。
    两个来源合并成一张表，GUI 只需要看这一个接口。
    """
    clients = []
    glasses_names = set()

    if _GLASSES is not None:
        try:
            for snap in _GLASSES.all():
                name = str(snap.get("name") or "").strip()
                if name:
                    glasses_names.add(name)
                clients.append({
                    "id": name,
                    "kind": "glasses",
                    "name": name,
                    "online": bool(snap.get("online")),
                    "ip": snap.get("ip") or "",
                    "last_seen": snap.get("last_seen"),
                    "idle_s": snap.get("idle_s"),
                    "pending": snap.get("pending", 0),
                    "battery": snap.get("battery"),
                    "page": snap.get("page") or "",
                    "app": snap.get("app") or "",
                    "firmware": snap.get("firmware") or "",
                    "capabilities": ["notify", "task", "install", "find", "voice"],
                })
        except Exception:
            pass

    now_r = time.time()
    relayed_names = set()
    with _relay_lock:
        for name, g in list(_relay_glasses.items()):
            if now_r - g["at"] > RELAY_TTL_S:
                del _relay_glasses[name]
                continue
            if name in glasses_names:
                continue                      # 眼镜自己也连上了电脑，直连数据更可信
            relayed_names.add(name)
            clients.append({
                "id": name,
                "kind": "glasses",
                "name": name,
                "online": bool(g["online"]),
                "ip": "",
                "last_seen": g["at"],
                "idle_s": round(now_r - g["at"], 1),
                "pending": g["pending"],
                "battery": None,             # 眼镜没有电量计
                "page": g["page"],
                "app": g["app"],
                "firmware": g["firmware"],
                "relayed": True,             # 状态由手机中继
                "capabilities": ["notify", "task", "install", "find", "voice"],
            })

    with _devices_lock:
        _cleanup_devices()
        for ip, d in _devices.items():
            name = str(d.get("name") or "").strip() or ip
            if name in glasses_names or name in relayed_names:
                continue                      # 眼镜已经在上面的表里，别重复
            clients.append({
                "id": name,
                "kind": d.get("kind") or "phone",
                "name": name,
                "online": True,
                "ip": ip,
                "last_seen": d.get("last_seen"),
                "idle_s": round(time.time() - d.get("last_seen", time.time()), 1),
                "pending": 0,
                "battery": None,
                "page": "",
                "app": "",
                "firmware": "",
                "capabilities": ["notify", "task"],
            })

    _merge_discovered(clients, glasses_names | relayed_names)
    clients.sort(key=lambda c: (0 if c["kind"] == "glasses" else 1, c["name"]))
    return make_response(True, {
        "count": len(clients),
        "glasses": sum(1 for c in clients if c["kind"] == "glasses"),
        "phones": sum(1 for c in clients if c["kind"] == "phone"),
        "clients": clients,
    })


@app.route("/api/clients/notify", methods=["POST"])
def api_clients_notify():
    """给某个客户端推一条通知（手机走任务通道不需要，眼镜走下行队列）。"""
    from flask import request
    data = request.get_json(silent=True) or {}
    name = str(data.get("name") or "").strip()
    text = str(data.get("text") or "").strip()
    if not text:
        return make_response(False, error="缺少 text")
    if _GLASSES is None:
        return make_response(False, error="眼镜登记模块不可用")
    ok = bool(_GLASSES.notify("TG HELPER", text, name))
    return make_response(ok, {"name": name, "queued": ok})


@app.route("/api/bridge/devices", methods=["GET"])
def api_bridge_devices():
    """查询已连接的手机/平板设备（供电脑 GUI 展示）"""
    with _devices_lock:
        _cleanup_devices()
        devices = [
            {
                "ip": ip,
                "name": d["name"],
                "last_seen": d["last_seen"],
                "count": d.get("count", 0),
            }
            for ip, d in _devices.items()
        ]
    return make_response(True, {"count": len(devices), "devices": devices})

# ==================== 设备管理 API ====================
def _iot_push_watch():
    """Tell the glasses the moment the device table changes.

    Polling got the delay down to eleven seconds, but the wearer asked for immediate, and the question channel already
    does exactly this. The table is hashed every couple of seconds; when the hash moves, one short message of kind iot is
    queued and the glasses fetch the list on receipt.
    """
    last = None
    while True:
        try:
            with app.test_request_context():
                payload = _devices_payload() if "_devices_payload" in globals() else None
            snap = json.dumps(payload, sort_keys=True, ensure_ascii=False)
            if last is not None and snap != last:
                _GLASSES.enqueue("iot", {"changed": 1}, "TGOS-P4")
                print("[iot-push] device table changed, queued", file=sys.stderr, flush=True)
            last = snap
        except Exception:
            pass
        time.sleep(2.0)


@app.route("/api/glasses/ping_iot", methods=["POST", "GET"])
def glasses_ping_iot():
    """Test hook: queue an iot message so the reaction can be observed without adding a device."""
    _GLASSES.enqueue("iot", {"changed": 1}, request.headers.get("X-Device-Name", "TGOS-P4"))
    return make_response(True, {"queued": 1})


@app.route("/api/iot/control", methods=["POST"])
def iot_control_by_body():
    """Control a device by sending its name in the body.

    The glasses build request URLs in C; percent-encoding a Chinese device name there is avoidable, so this endpoint takes
    the name in JSON instead of the path.
    """
    data = request.get_json(silent=True) or {}
    name = (data.get("device") or "").strip()
    cmd = (data.get("command") or "").strip()
    if not name or not cmd:
        return make_response(False, error="device and command are required")
    dev = iot_manager.get_device(name)
    if not dev:
        return make_response(False, error=f"Device '{name}' not found")
    result = iot_manager.send_to_device(name, cmd)
    return make_response(True, {"result": result})


@app.route("/api/devices", methods=["GET"])
@require_api_key
def list_devices():
    """获取所有设备列表"""
    devices = iot_manager.list_devices()
    return make_response(True, devices)

@app.route("/api/devices/<device_name>/control", methods=["POST"])
@require_api_key
def control_device(device_name):
    """控制设备
    请求体 JSON: {"command": "on"} 或 {"command": "off"} (布尔类)
                或 {"command": "预设指令名称"} (复杂类)
    """
    data = request.get_json()
    if not data or "command" not in data:
        return make_response(False, error="Missing 'command' field")
    command = data["command"]
    dev = iot_manager.get_device(device_name)
    if not dev:
        return make_response(False, error=f"Device '{device_name}' not found")
    if dev.device_type == "bool":
        result = iot_manager.send_to_device(device_name, command)
    else:
        result = iot_manager.send_to_device(device_name, command)
    return make_response(True, {"result": result})

@app.route("/api/devices/<device_name>/bool", methods=["POST"])
@require_api_key
def control_bool_device(device_name):
    """控制布尔设备（专用）"""
    data = request.get_json()
    if not data or "state" not in data:
        return make_response(False, error="Missing 'state' field (on/off)")
    state = data["state"].lower()
    if state not in ("on", "off"):
        return make_response(False, error="State must be 'on' or 'off'")
    dev = iot_manager.get_device(device_name)
    if not dev:
        return make_response(False, error=f"Device '{device_name}' not found")
    if dev.device_type != "bool":
        return make_response(False, error=f"Device '{device_name}' is not a bool device")
    result = iot_manager.send_to_device(device_name, state)
    return make_response(True, {"result": result})

@app.route("/api/devices/<device_name>/complex", methods=["POST"])
@require_api_key
def control_complex_device(device_name):
    """控制复杂设备"""
    data = request.get_json()
    if not data or "command" not in data:
        return make_response(False, error="Missing 'command' field")
    command = data["command"]
    dev = iot_manager.get_device(device_name)
    if not dev:
        return make_response(False, error=f"Device '{device_name}' not found")
    if dev.device_type != "complex":
        return make_response(False, error=f"Device '{device_name}' is not a complex device")
    result = iot_manager.send_to_device(device_name, command)
    return make_response(True, {"result": result})

# ==================== 传感器管理 API ====================
@app.route("/api/sensors", methods=["GET"])
@require_api_key
def list_sensors():
    """获取所有传感器列表"""
    sensors = [s.to_dict() for s in iot_manager.sensors.values()]
    return make_response(True, sensors)

# ==================== 触发器管理 API ====================
@app.route("/api/triggers", methods=["GET"])
@require_api_key
def list_triggers():
    """获取所有触发器"""
    triggers = iot_manager.get_triggers()
    return make_response(True, triggers)

@app.route("/api/triggers", methods=["POST"])
@require_api_key
def add_trigger():
    """添加触发器
    请求体 JSON: {"name": "xxx", "sensor_name": "xxx", "match_pattern": "", "tasks": [...]}
    """
    data = request.get_json()
    if not data or "name" not in data or "sensor_name" not in data:
        return make_response(False, error="Missing 'name' or 'sensor_name'")
    # 复用 tools.ai_add_trigger 的逻辑
    from tools import Tools
    # 注意：需要临时创建 Tools 实例或直接调用 iot_manager.add_trigger
    trigger_data = {
        "name": data["name"],
        "sensor_name": data["sensor_name"],
        "match_pattern": data.get("match_pattern", ""),
        "tasks": data.get("tasks", []),
        "enabled": data.get("enabled", True)
    }
    if iot_manager.add_trigger(trigger_data):
        return make_response(True, {"message": f"Trigger '{data['name']}' added"})
    else:
        return make_response(False, error=f"Trigger '{data['name']}' already exists")

@app.route("/api/triggers/<trigger_name>", methods=["DELETE"])
@require_api_key
def delete_trigger(trigger_name):
    """删除触发器"""
    if iot_manager.remove_trigger(trigger_name):
        return make_response(True, {"message": f"Trigger '{trigger_name}' deleted"})
    else:
        return make_response(False, error=f"Trigger '{trigger_name}' not found")

# ==================== 日志 API ====================
@app.route("/api/logs", methods=["GET"])
@require_api_key
def get_logs():
    """获取设备日志，参数 ?limit=100"""
    limit = request.args.get("limit", 100, type=int)
    from iot_logger import iot_logger
    logs = iot_logger.get_logs(limit)
    return make_response(True, logs)

# ==================== 工具 API ====================
@app.route("/api/tools/screenshot", methods=["POST"])
@require_api_key
def api_screenshot():
    """截取屏幕截图"""
    result = tools.screenshot()
    return make_response(True, {"result": result})

@app.route("/api/tools/execute_command", methods=["POST"])
@require_api_key
def api_execute_command():
    """执行系统命令（危险操作，请谨慎使用）"""
    data = request.get_json()
    if not data or "command" not in data:
        return make_response(False, error="Missing 'command' field")
    command = data["command"]
    cwd = data.get("cwd", None)
    result = tools.execute_command(command, cwd)
    return make_response(True, result)

@app.route("/api/tools/read_file", methods=["POST"])
@require_api_key
def api_read_file():
    """读取文件内容"""
    data = request.get_json()
    if not data or "filepath" not in data:
        return make_response(False, error="Missing 'filepath' field")
    filepath = data["filepath"]
    max_chars = data.get("max_chars", 8000000)
    result = tools.read_file(filepath, max_chars)
    return make_response(True, {"result": result})

@app.route("/api/tools/write_file", methods=["POST"])
@require_api_key
def api_write_file():
    """写入文件"""
    data = request.get_json()
    if not data or "filepath" not in data or "content" not in data:
        return make_response(False, error="Missing 'filepath' or 'content'")
    result = tools.write_file(data["filepath"], data["content"])
    return make_response(True, {"result": result})

@app.route("/api/tools/list_directory", methods=["POST"])
@require_api_key
def api_list_directory():
    """列出目录内容"""
    data = request.get_json()
    path = data.get("path", ".") if data else "."
    result = tools.list_directory(path)
    return make_response(True, {"result": result})

@app.route("/api/tools/open_browser", methods=["POST"])
@require_api_key
def api_open_browser():
    """打开浏览器"""
    data = request.get_json()
    if not data or "url" not in data:
        return make_response(False, error="Missing 'url'")
    result = tools.open_browser(data["url"])
    return make_response(True, {"result": result})

@app.route("/api/tools/list", methods=["GET"])
@require_api_key
def api_tools_list():
    """电脑工具分类抽屉（tool_prompts 目录）：仅返回分类名，供手机 AI 概览；
    需要某分类全部工具详细介绍时用 GET /api/tools/prompt?keyword=<分类名>"""
    prompt_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "tool_prompts")
    categories = []
    if os.path.isdir(prompt_dir):
        for fname in sorted(os.listdir(prompt_dir)):
            if fname.endswith('.txt'):
                categories.append(fname[:-4])  # 去 .txt 扩展名
    return make_response(True, {"count": len(categories), "categories": categories})

@app.route("/api/tools/prompt", methods=["GET"])
@require_api_key
def api_tools_prompt():
    """按分类关键词读取电脑工具详细介绍+注意事项（tool_prompts 抽屉文件全文）"""
    keyword = (request.args.get("keyword") or "").strip()
    if not keyword:
        return make_response(False, error="Missing 'keyword'")
    prompt_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "tool_prompts")
    if not os.path.isdir(prompt_dir):
        return make_response(False, error="tool_prompts 目录不存在")
    kw = keyword.lower()
    for fname in os.listdir(prompt_dir):
        if kw in fname.lower():
            try:
                with open(os.path.join(prompt_dir, fname), 'r', encoding='utf-8') as f:
                    return make_response(True, {"file": fname, "content": f.read()})
            except Exception as e:
                return make_response(False, error=f"读取失败: {e}")
    avail = "，".join(sorted(f[:-4] for f in os.listdir(prompt_dir) if f.endswith('.txt')))
    return make_response(False, error=f"未找到包含「{keyword}」的分类。可用分类: {avail}")

@app.route("/api/tools/execute", methods=["POST"])
@require_api_key
def api_tools_execute():
    """手机直接调用电脑工具（绕过电脑 Agent）
    请求体: {"tool": "read_file", "tool_input": {"filepath": "..."}}
    """
    data = request.get_json() or {}
    tool_name = str(data.get("tool", "")).strip()
    tool_input = data.get("tool_input") or {}
    if not tool_name:
        return make_response(False, error="Missing 'tool' field")
    if tool_name.startswith('_'):
        return make_response(False, error="非法工具名")
    tool_method = getattr(tools, tool_name, None)
    if not callable(tool_method):
        return make_response(False, error=f"未知工具 {tool_name}，可用 GET /api/tools/list 查询全部工具")
    try:
        if isinstance(tool_input, dict):
            result = tool_method(**tool_input)
        else:
            result = tool_method(tool_input)
        return make_response(True, {"result": result})
    except TypeError as e:
        return make_response(False, error=f"工具调用参数错误：{e}")
    except Exception as e:
        return make_response(False, error=f"工具执行异常：{e}")

# ==================== 桥接信息（手机发现电脑） ====================
@app.route("/api/bridge/info", methods=["GET"])
def bridge_info():
    """返回桥接服务信息，供手机/平板端发现与配对"""
    try:
        import socket as _socket
        hostname = _socket.gethostname()
    except Exception:
        hostname = "unknown"
    return make_response(True, {
        "name": "TG HELPER Bridge",
        "version": getattr(config, "banben", "V0.2.6"),
        "hostname": hostname,
        "auth_required": bool(API_KEY),
        "features": ["agent_task", "memory_sync", "iot", "tools"],
    })

# ==================== 手机委派任务到电脑 Agent ====================
# ==================== 设备委托 → Web 聊天区消息 ====================
# 台灯/眼镜通过 5001 桥接委托的任务，完成后除了回传给设备，也会像 QQ/微信消息那样
# 通过 SSE 出现在 TG HELPER 的聊天窗口（type=device_user / device_ai，source=设备名）。
_CHAT_PUBLISH = None


def set_chat_publisher(fn):
    global _CHAT_PUBLISH
    _CHAT_PUBLISH = fn


def _publish_chat_event(kind, text, source):
    try:
        if _CHAT_PUBLISH is not None and text:
            _CHAT_PUBLISH(kind, str(text), str(source or "设备"))
    except Exception:
        pass


# 由 Web 聊天线路（与输入框相同）执行的任务：完成后不再额外推 device_ai 气泡（聊天流里已经显示）
_WEBCHAT_TASKS = set()


def mark_webchat_task(task_id, flag=True):
    try:
        if flag:
            _WEBCHAT_TASKS.add(task_id)
        else:
            _WEBCHAT_TASKS.discard(task_id)
    except Exception:
        pass


def _is_webchat_task(task_id):
    try:
        return task_id in _WEBCHAT_TASKS
    except Exception:
        return False


def _decode_header_text(value):
    """HTTP 头按 latin-1 解码；设备（台灯/眼镜）把 UTF-8 中文名直接放头里，这里还原成原文。"""
    value = str(value or "").strip()
    if not value:
        return ""
    try:
        return value.encode("latin-1").decode("utf-8")
    except Exception:
        return value


def _device_source_from_task(task):
    """从任务前缀 [来自智能台灯/台灯L2] / [来自智能眼镜/TGOS-P4] 还原聊天区显示名。"""
    task = str(task or "")
    if "来自智能台灯" in task:
        base = "台灯"
    elif "来自智能眼镜" in task:
        base = "眼镜"
    else:
        return ""
    try:
        seg = task[task.find("来自"):].split("]", 1)[0]
        if "/" in seg:
            name = seg.split("/", 1)[1].strip()
            if name:
                return name
    except Exception:
        pass
    return base


class AgentTaskRunner:
    """执行手机/平板委派的电脑 Agent 任务。

    两种模式：
    - 独立进程模式（默认）：本类后台线程内跑 Agent，结果回传手机。
    - GUI 进程内模式：GUI 调用 set_executor() 注入执行器，任务走电脑完整
      GUI Agent 工作流（手机消息以「来自手机AI同事」气泡进入 GUI 对话，
      思考/工具/回复全部显示在 GUI 聊天区），桥接只做网络中转。
    """
    _active_tasks = {}
    _task_lock = threading.Lock()
    _MAX_TASKS = 50  # 最多保留任务记录数（防止内存膨胀）
    _task_executor = None  # GUI 进程内模式：callable(task_id, task, persona, auto_confirm, max_iterations)

    @classmethod
    def set_executor(cls, fn):
        """GUI 进程内模式：注入外部执行器（由 GUI 的 Agent 执行任务）"""
        cls._task_executor = fn

    @classmethod
    def submit_task(cls, task: str, persona: str = "TGAI", auto_confirm: bool = True, max_iterations: int = 30) -> str:
        """提交任务：立即返回 task_id，后台线程执行"""
        import uuid
        task_id = uuid.uuid4().hex[:12]
        record = {
            "task_id": task_id,
            "task": task[:500],
            "persona": persona,
            "status": "running",   # running / done / error
            "final": "",
            "messages": [],
            "error": "",
            "created_at": time.time(),
            "updated_at": time.time(),
        }
        with cls._task_lock:
            cls._active_tasks[task_id] = record
            cls._cleanup_locked()
        target = cls._execute_via_executor if cls._task_executor else cls._execute
        t = threading.Thread(
            target=target,
            args=(task_id, task, persona, auto_confirm, max_iterations),
            daemon=True,
        )
        t.start()
        return task_id

    @classmethod
    def _cleanup_locked(cls):
        """保留最近 _MAX_TASKS 条记录（持有锁时调用）"""
        while len(cls._active_tasks) > cls._MAX_TASKS:
            oldest = min(cls._active_tasks.values(), key=lambda r: r["created_at"])
            cls._active_tasks.pop(oldest["task_id"], None)

    @classmethod
    def _execute(cls, task_id: str, task: str, persona: str, auto_confirm: bool, max_iterations: int):
        """独立进程模式：本类内置 Agent 执行"""
        try:
            result = cls._run_task_impl(task, persona, auto_confirm, max_iterations)
            cls._mark_done(task_id, result.get("final", ""), result.get("messages", []))
        except Exception as e:
            cls._mark_error(task_id, str(e))

    @classmethod
    def _execute_via_executor(cls, task_id: str, task: str, persona: str, auto_confirm: bool, max_iterations: int):
        """GUI 进程内模式：调用 GUI 注入的执行器（GUI Agent 完整工作流）"""
        try:
            if cls._task_executor:
                cls._task_executor(task_id, task, persona, auto_confirm, max_iterations)
        except Exception as e:
            cls._mark_error(task_id, str(e))

    @classmethod
    def _mark_done(cls, task_id: str, final: str, messages=None):
        origin = ""
        with cls._task_lock:
            rec = cls._active_tasks.get(task_id)
            if rec:
                rec["status"] = "done"
                rec["final"] = final or ""
                if messages:
                    rec["messages"] = messages
                rec["updated_at"] = time.time()
                origin = str(rec.get("task", ""))
        # Give the answer back to the glasses that asked. Before this the result only existed in the task table on the
        # computer, so the wearer was never told what came of the request.
        try:
            if final and _GLASSES is not None and "来自智能眼镜" in origin:
                _GLASSES.enqueue("say", {"text": str(final)[:900]}, _glasses_name())
        except Exception:
            pass
        # 同时把设备委托的回答显示到 TG HELPER 聊天窗口（与 QQ 消息一致）
        try:
            src_label = _device_source_from_task(origin)
            if final and src_label and not _is_webchat_task(task_id):
                _publish_chat_event("device_ai", str(final), src_label)
        except Exception:
            pass

    @classmethod
    def _mark_error(cls, task_id: str, error: str):
        origin = ""
        with cls._task_lock:
            rec = cls._active_tasks.get(task_id)
            if rec:
                rec["status"] = "error"
                rec["error"] = str(error)
                rec["updated_at"] = time.time()
                origin = str(rec.get("task", ""))
        try:
            src_label = _device_source_from_task(origin)
            if src_label and not _is_webchat_task(task_id):
                _publish_chat_event("device_ai", "任务执行失败：" + str(error), src_label)
        except Exception:
            pass

    @classmethod
    def get_status(cls, task_id: str):
        """查询任务状态；不存在返回 None"""
        with cls._task_lock:
            rec = cls._active_tasks.get(task_id)
            if not rec:
                return None
            return {
                "task_id": rec["task_id"],
                "status": rec["status"],
                "final": rec["final"],
                "messages": rec["messages"],
                "error": rec["error"],
                "created_at": rec["created_at"],
                "updated_at": rec["updated_at"],
            }

    @classmethod
    def _run_task_impl(cls, task: str, persona: str = "TGAI", auto_confirm: bool = True, max_iterations: int = 30):
        from agent import AIAgent
        from skill_manager import SkillManager
        from config import AgentConfig

        # 动态加载最新配置：GUI 保存的 AI key/模型等修改立即生效，无需重启桥接服务
        fresh_config = AgentConfig()
        task_memory = Memory(fresh_config.memory_dir, persona_name=persona)
        collected = {"messages": [], "final": ""}

        def confirm_callback(msg):
            # 远程任务：auto_confirm=True 时自动放行危险操作
            return auto_confirm

        def output_callback(msg):
            collected["messages"].append({"role": "assistant", "content": msg})
            collected["final"] = msg

        def system_output_callback(msg):
            collected["messages"].append({"role": "system", "content": str(msg)[:2000]})

        task_tools = Tools(task_memory,
                           confirm_callback=confirm_callback,
                           output_callback=output_callback,
                           task_scheduler=None,
                           gui=None)
        skill_manager = SkillManager(getattr(fresh_config, 'skills_dirs', ["./skills"]))
        agent = AIAgent(fresh_config, task_memory, task_tools, skill_manager=skill_manager)
        agent.output_callback = output_callback
        agent.system_output_callback = system_output_callback
        task_memory.set_ai_summarize_callback(agent._summarize_callback)

        try:
            # 限制迭代次数（agent.run 内部默认为 30，这里通过 stop_event 兜底）
            if max_iterations and max_iterations < 30:
                agent.stop_event = threading.Event()
                _orig_call = agent.call_llm
                counter = {"n": 0}
                def _wrapped_call(messages, retries=3, base_delay=2):
                    counter["n"] += 1
                    if counter["n"] >= max_iterations:
                        agent.stop_event.set()
                    return _orig_call(messages, retries, base_delay)
                agent.call_llm = _wrapped_call
            agent.run(task)
        finally:
            try:
                task_memory.shutdown()
            except Exception:
                pass
        return {
            "final": collected["final"],
            "messages": collected["messages"][-10:],  # 只返回最近消息，避免响应过大
            "persona": persona,
        }

@app.route("/api/agent/task", methods=["POST"])
@require_api_key
def api_agent_task():
    """手机委派任务到电脑 Agent（异步提交）
    请求体 JSON: {"task": "...", "persona": "TGAI", "auto_confirm": true, "max_iterations": 30}
    立即返回 task_id，手机轮询 /api/agent/task/status/<task_id> 获取结果
    """
    data = request.get_json()
    if not data or not data.get("task"):
        return make_response(False, error="Missing 'task' field")
    task = data["task"]
    # Where the user is speaking from. The glasses reach this endpoint exactly like the phone, and the agent must know
    # it: a task typed on a phone and a task spoken through the glasses need different answers.
    device_kind = (request.headers.get("X-Device-Kind")
                   or data.get("device_kind") or "phone").strip().lower()
    device_name = _decode_header_text(request.headers.get("X-Device-Name") or data.get("device_name") or "")
    raw_task = str(task)
    # 设备委托：先像 QQ 消息一样把“设备说的话”推到 TG HELPER 聊天区
    if device_kind in ("glasses", "lamp"):
        label = device_name or ("智能眼镜" if device_kind == "glasses" else "智能台灯")
        _publish_chat_event("device_user", raw_task, label)
    if device_kind == "glasses":
        task = ("[来自智能眼镜" + (("/" + device_name) if device_name else "") + "] " + task)
    elif device_kind == "lamp":
        task = ("[来自智能台灯" + (("/" + device_name) if device_name else "") + "] " + task)
    persona = data.get("persona", getattr(config, 'current_personality', 'TGAI'))
    auto_confirm = data.get("auto_confirm", True)
    max_iterations = int(data.get("max_iterations", 30))
    if max_iterations > 100:
        max_iterations = 100
    task_id = AgentTaskRunner.submit_task(task, persona, auto_confirm, max_iterations)
    return make_response(True, {"task_id": task_id, "status": "running"})

@app.route("/api/agent/task/status/<task_id>", methods=["GET"])
@require_api_key
def api_agent_task_status(task_id):
    """手机轮询任务状态：running / done / error + 最终输出"""
    rec = AgentTaskRunner.get_status(task_id)
    if rec is None:
        return make_response(False, error="任务不存在或已过期")
    return make_response(True, rec)

@app.route("/api/agent/tasks", methods=["GET"])
@require_api_key
def api_agent_tasks():
    """返回最近委派任务列表（供电脑 GUI 把手机委派记录同步显示到聊天区）"""
    with AgentTaskRunner._task_lock:
        tasks = sorted(
            AgentTaskRunner._active_tasks.values(),
            key=lambda r: r["created_at"], reverse=True
        )[:20]
        result = [{
            "task_id": t["task_id"],
            "task": t["task"],
            "persona": t["persona"],
            "status": t["status"],
            "final": t["final"],
            "error": t.get("error", ""),
            "created_at": t["created_at"],
            "updated_at": t["updated_at"],
        } for t in tasks]
    return make_response(True, {"tasks": result})

@app.route("/api/agent/status", methods=["GET"])
@require_api_key
def api_agent_status():
    """查询 Agent 服务状态与当前人格"""
    try:
        persona_dir = os.path.join(config.memory_dir, getattr(config, 'current_personality', 'TGAI'))
        mem_count = 0
        if os.path.exists(os.path.join(persona_dir, '长期记忆.txt')):
            with open(os.path.join(persona_dir, '长期记忆.txt'), 'r', encoding='utf-8') as f:
                mem_count = len([l for l in f if l.strip()])
        return make_response(True, {
            "persona": getattr(config, 'current_personality', 'TGAI'),
            "model": config.ai_model,
            "base_url": config.ai_base_url,
            "long_term_count": mem_count,
            "bridge_version": getattr(config, 'banben', 'V0.2.6'),
        })
    except Exception as e:
        return make_response(False, error=str(e))

# ==================== 记忆同步（手机 ⇄ 电脑） ====================
@app.route("/api/memory/export", methods=["GET"])
@require_api_key
def api_memory_export():
    """导出指定人格的记忆（供手机端拉取）
    参数: ?persona=TGAI
    """
    persona = request.args.get("persona", getattr(config, 'current_personality', 'TGAI'))
    try:
        mem = Memory(config.memory_dir, persona_name=persona)
        data = mem.export_json()
        try:
            mem.shutdown()
        except Exception:
            pass
        return make_response(True, data)
    except Exception as e:
        return make_response(False, error=str(e))

@app.route("/api/memory/import", methods=["POST"])
@require_api_key
def api_memory_import():
    """手机端推送记忆到电脑（增量合并）
    请求体 JSON: {"persona": "TGAI", "memory": {"long_term": [...], "short_term": [...]}}
    """
    data = request.get_json()
    if not data or "memory" not in data:
        return make_response(False, error="Missing 'memory' field")
    persona = data.get("persona", getattr(config, 'current_personality', 'TGAI'))
    try:
        mem = Memory(config.memory_dir, persona_name=persona)
        result = mem.import_json(data["memory"], source="mobile")
        try:
            mem.shutdown()
        except Exception:
            pass
        return make_response(True, result)
    except Exception as e:
        return make_response(False, error=str(e))

@app.route("/api/memory/status", methods=["GET"])
@require_api_key
def api_memory_status():
    """查询电脑记忆概况"""
    persona = request.args.get("persona", getattr(config, 'current_personality', 'TGAI'))
    try:
        mem = Memory(config.memory_dir, persona_name=persona)
        data = {
            "persona": persona,
            "long_term_count": len(mem.get_long_term_entries()),
            "short_term_lines": len(mem._short_term_lines),
            "summaries": len(mem.get_summaries(max_count=999)),
            "memory_dir": str(mem.persona_dir),
        }
        try:
            mem.shutdown()
        except Exception:
            pass
        return make_response(True, data)
    except Exception as e:
        return make_response(False, error=str(e))

# ==================== 健康检查 ====================
# ==================== 智能眼镜（客户端模型） ====================
#
# 眼镜和手机端一样，是 TGH 的客户端。PC 侧不监听额外端口、不做 UDP 发现、也不要求眼镜开 WebSocket
# 服务；眼镜按固定间隔发心跳登记自己，TGH 要说的文本和要它做的动作都排进队列，等它来取。
#
#   POST /api/glasses/heartbeat   {battery, page, app, firmware}   -> {id, online, ...}
#   GET  /api/glasses/inbox?since=N&name=...                       -> {messages:[...]}
#   POST /api/glasses/ack         {up_to, name}                    -> {dropped}
#   GET  /api/glasses/status                                       -> 所有会话

try:
    from ai_hardware.glasses_registry import REGISTRY as _GLASSES
except Exception:                                    # 让 api_server 在没有该模块时仍能启动
    _GLASSES = None


def _glasses_name():
    """设备名：优先 X-Device-Name，其次 body/query 里的 name。"""
    from flask import request
    name = (request.headers.get("X-Device-Name") or "").strip()
    if name:
        return name
    data = request.get_json(silent=True) or {}
    return (str(data.get("name") or "").strip()
            or str(request.args.get("name") or "").strip())


@app.route("/api/glasses/heartbeat", methods=["POST"])
@require_api_key
def glasses_heartbeat():
    if _GLASSES is None:
        return make_response(False, error="眼镜登记模块不可用")
    from flask import request
    data = request.get_json(silent=True) or {}
    name = _glasses_name()
    sess = _GLASSES.session(name)
    sess.touch(battery=data.get("battery"),
               page=data.get("page"),
               app=data.get("app"),
               firmware=data.get("firmware"),
               ip=request.remote_addr)
    snap = sess.snapshot()
    return make_response(True, {
        "id": snap["name"],
        "online": snap["online"],
        "pending": snap["pending"],
        "server_time": snap["last_seen"],
    })


@app.route("/api/glasses/inbox", methods=["GET"])
@require_api_key
def glasses_inbox():
    if _GLASSES is None:
        return make_response(False, error="眼镜登记模块不可用")
    from flask import request
    name = _glasses_name()
    sess = _GLASSES.session(name)
    sess.touch(ip=request.remote_addr)
    try:
        since = int(request.args.get("since") or 0)
    except Exception:
        since = 0
    try:
        limit = max(1, min(16, int(request.args.get("limit") or 8)))
    except Exception:
        limit = 8
    msgs = sess.drain(since=since, limit=limit)
    # Hand back only the newest question. The queue keeps whatever was never acknowledged, and the glasses were
    # answering a stale question from hours earlier while the fresh one waited behind it.
    if len(msgs) > 1:
        msgs = msgs[-1:]
    return make_response(True, {
        "messages": msgs,
        "next_since": since,
        "online": sess.online,
    })


_boot_purge_done = False
_ask_lock = threading.Lock()
_ask_pending = {}


@app.route("/api/glasses/ask", methods=["POST"])
@require_api_key
def glasses_ask():
    """Ask the wearer a question on the glasses and wait for the gesture.

    Body: {"name": optional, "text": "...", "kind": "yesno"|"choice", "wait_s": 60}
    Right swipe answers 1 (agree / A), left answers 2 (refuse / B). Returns {"answer": 0|1|2, "answered": bool}.
    The desktop agent calls this through its tool; a timeout means the wearer did not answer, which is not "no".
    """
    data = request.get_json(silent=True) or {}
    text = str(data.get("text") or "").strip()
    if not text:
        return make_response(False, error="missing text")
    kind = 1 if str(data.get("kind") or "yesno").lower() in ("choice", "ab") else 0
    try:
        wait_s = float(data.get("wait_s") or 60)
    except Exception:
        wait_s = 60.0
    wait_s = max(1.0, min(600.0, wait_s))
    if _GLASSES is None:
        return make_response(False, error="glasses registry unavailable")
    ask_id = uuid.uuid4().hex[:10]
    ev = threading.Event()
    with _ask_lock:
        _ask_pending[ask_id] = {"event": ev, "answer": 0, "at": time.time()}
    # A new question supersedes any that is still queued: otherwise the wearer answers an old one and the agent
    # waiting for this one times out, which is exactly what the field tests kept producing.
    try:
        sess = _GLASSES.session(_glasses_name())
        with _ask_lock:
            stale = [m for m in getattr(sess, "_pending", []) if m.get("kind") == "ask"]
            if stale:
                sess._pending = [m for m in sess._pending if m.get("kind") != "ask"]
    except Exception:
        pass
    _GLASSES.enqueue("ask", {"ask_id": ask_id, "text": text, "kind": kind}, _glasses_name())
    answered = ev.wait(wait_s)
    with _ask_lock:
        rec = _ask_pending.pop(ask_id, {"answer": 0})
    return make_response(True, {"ask_id": ask_id, "answered": bool(answered),
                                "answer": int(rec.get("answer") or 0), "kind": kind})


@app.route("/api/glasses/answer", methods=["POST"])
@require_api_key
def glasses_answer():
    """The glasses report what the wearer chose: 1 agree/A, 2 refuse/B."""
    data = request.get_json(silent=True) or {}
    ask_id = str(data.get("ask_id") or "").strip()
    try:
        ans = int(data.get("answer") or 0)
    except Exception:
        ans = 0
    with _ask_lock:
        rec = _ask_pending.get(ask_id)
        print("[glasses-answer] got ask_id=%r answer=%d waiting=%r" % (ask_id, ans, list(_ask_pending.keys())),
              file=sys.stderr, flush=True)
        if rec is None:
            return make_response(False, error="unknown or expired ask_id")
        rec["answer"] = ans
        rec["event"].set()
    return make_response(True, {"ask_id": ask_id, "answer": ans})


@app.route("/api/glasses/ack", methods=["POST"])
@require_api_key
def glasses_ack():
    if _GLASSES is None:
        return make_response(False, error="眼镜登记模块不可用")
    from flask import request
    data = request.get_json(silent=True) or {}
    name = _glasses_name()
    try:
        up_to = int(data.get("up_to") or 0)
    except Exception:
        up_to = 0
    sess = _GLASSES.session(name)
    sess.touch(ip=request.remote_addr)
    dropped = sess.ack(up_to)
    # The registry's ack bookkeeping did not actually remove the message from the pending list, so the same question
    # came back on every poll and the wearer kept answering it instead of the current one. Drop it here as well.
    try:
        before = len(sess._pending)
        sess._pending = [m for m in sess._pending if int(m.get("id", 0)) > up_to]
        dropped = max(dropped, before - len(sess._pending))
    except Exception:
        pass
    return make_response(True, {"dropped": dropped, "up_to": up_to})


@app.route("/api/glasses/status", methods=["GET"])
@require_api_key
def glasses_status():
    if _GLASSES is None:
        return make_response(False, error="眼镜登记模块不可用")
    return make_response(True, {
        "any_online": _GLASSES.any_online(),
        "sessions": _GLASSES.all(),
    })


@app.route("/api/health", methods=["GET"])
def health_check():
    return jsonify({"status": "ok", "timestamp": time.time()})

# ==================== 手机扫码配对（二维码） ====================

def get_lan_ip():
    """获取本机局域网 IP（供手机扫码访问）"""
    try:
        import socket
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            # 不需要真正连接，仅通过 UDP 路由获取本机出口 IP
            s.connect(("8.8.8.8", 80))
            return s.getsockname()[0]
        finally:
            s.close()
    except Exception:
        return None

def print_qr_terminal(content):
    """在终端输出二维码（多库降级链：segno → qrcode → pyqrcode）"""
    try:
        import segno
        segno.make(content).terminal()
        return True
    except ImportError:
        pass
    try:
        import qrcode
        qr = qrcode.QRCode(border=1)
        qr.add_data(content)
        qr.make(fit=True)
        qr.print_ascii(invert=True)
        return True
    except ImportError:
        pass
    try:
        import pyqrcode
        pyqrcode.create(content).terminal()
        return True
    except ImportError:
        pass
    return False

def save_qr_png(content, path):
    """保存二维码 PNG（需 segno + pillow / pypng），失败静默跳过"""
    try:
        import segno
        segno.make(content, error='m').save(path, scale=6, border=2)
        return True
    except Exception:
        return False

# ==================== UDP 局域网发现（手机搜电脑，免扫码） ====================

def start_udp_discovery(port=5002):
    """监听 UDP 广播：手机发 TG_HELPER_DISCOVER → 响应 TG_HELPER_RESP:<hostname>:5001"""
    import socket as _sock

    def _listen():
        try:
            sock = _sock.socket(_sock.AF_INET, _sock.SOCK_DGRAM, _sock.IPPROTO_UDP)
            sock.setsockopt(_sock.SOL_SOCKET, _sock.SO_REUSEADDR, 1)
            sock.bind(("", port))
            sock.settimeout(1.0)
        except Exception as e:
            print(f"[Bridge] UDP 发现监听失败(端口 {port}): {e}")
            return
        hostname = "unknown"
        try:
            hostname = _sock.gethostname()
        except Exception:
            pass
        while True:
            try:
                data, addr = sock.recvfrom(1024)
                if data.strip() == b"TG_HELPER_DISCOVER":
                    sock.sendto(f"TG_HELPER_RESP:{hostname}:5001".encode(), addr)
            except _sock.timeout:
                continue
            except Exception:
                continue

    threading.Thread(target=_listen, daemon=True).start()

# 启动 UDP 发现（GUI/命令行启动桥接服务时生效）
start_udp_discovery()

# ==================== 配对验证码端点（手机输码免扫码） ====================

@app.route("/api/bridge/code", methods=["POST"])
def api_bridge_code():
    """手机输入电脑 GUI 上显示的配对验证码，换取连接信息（无需摄像头扫码）
    请求体: {"code": "123456"}  →  data: {"url": "http://IP:5001", "key": "API_KEY"}
    """
    data = request.get_json(silent=True) or {}
    code = str(data.get("code", "")).strip()
    if not BRIDGE_CODE:
        return make_response(False, error="电脑未启用配对验证码，请在 GUI『手机桥接』中生成后重启桥接服务")
    if code != BRIDGE_CODE:
        return make_response(False, error="验证码错误")
    url = f"http://{get_lan_ip() or '127.0.0.1'}:5001"
    return make_response(True, {"url": url, "key": API_KEY})

# ==================== 启动服务器 ====================
def main():
    import argparse
    parser = argparse.ArgumentParser(description="TG Home API Server")
    parser.add_argument("--host", default="0.0.0.0", help="监听地址 (默认 0.0.0.0，供手机/平板局域网访问)")
    parser.add_argument("--port", type=int, default=5001, help="监听端口 (默认 5001)")
    parser.add_argument("--debug", action="store_true", help="启用调试模式")
    args = parser.parse_args()
    
    print(f"Starting TG HELPER Bridge Server on http://{args.host}:{args.port}")
    print("=== 手机/平板端配对说明 ===")
    print("1. 确保手机与电脑处于同一局域网")
    print("2. 用手机 TG HELPER『设置 → 电脑协作 → 扫码连接』扫描下方二维码，自动完成配置")

    lan_ip = get_lan_ip()
    if lan_ip:
        connect_url = f"http://{lan_ip}:{args.port}"
        if API_KEY:
            connect_url += f"?key={API_KEY}"
        print(f"   电脑地址: {connect_url}")
        print("   二维码（手机扫码自动填入地址与令牌）：")
        qr_ok = print_qr_terminal(connect_url)
        if not qr_ok:
            print("   （未安装 segno / qrcode / pyqrcode，无法显示二维码。")
            print("     可执行 pip install segno 后重启获得二维码，或按上面的地址手动填写。）")
        # 保存二维码 PNG 到桌面（需 segno + pillow/pypng）
        try:
            desktop = os.path.join(os.path.expanduser("~"), "Desktop")
            if not os.path.isdir(desktop):
                desktop = os.path.dirname(os.path.abspath(__file__))
            png_path = os.path.join(desktop, "TG_HELPER_配对二维码.png")
            if save_qr_png(connect_url, png_path):
                print(f"   二维码图片已保存: {png_path}")
        except Exception:
            pass
    else:
        print(f"   ⚠️ 无法自动获取局域网 IP，请手动填写: http://<本机局域网IP>:{args.port}")

    if not API_KEY:
        print("   ⚠️ 当前未设置 API Key 认证（环境变量 TG_API_KEY），局域网内任何人可访问！")
        print("   建议设置 TG_API_KEY 环境变量后再开启桥接。")
    print("Available endpoints:")
    print("  GET  /api/bridge/info")
    print("  GET  /api/health")
    print("  POST /api/agent/task       (手机委派任务给电脑)")
    print("  GET  /api/agent/status")
    print("  GET  /api/memory/export")
    print("  POST /api/memory/import")
    print("  GET  /api/memory/status")
    print("  GET  /api/devices")
    print("  POST /api/devices/<name>/control")
    print("  POST /api/devices/<name>/bool")
    print("  POST /api/devices/<name>/complex")
    print("  GET  /api/sensors")
    print("  GET  /api/triggers")
    print("  POST /api/triggers")
    print("  DELETE /api/triggers/<name>")
    print("  GET  /api/logs")
    print("  POST /api/tools/screenshot")
    print("  POST /api/tools/execute_command")
    print("  POST /api/tools/read_file")
    print("  POST /api/tools/write_file")
    print("  POST /api/tools/list_directory")
    print("  POST /api/tools/open_browser")
    if API_KEY:
        print("API Key authentication enabled. Set 'X-API-Key' header or 'api_key' param.")
    else:
        print("No API key set. To enable authentication, set environment variable TG_API_KEY.")
    
    app.run(host=args.host, port=args.port, debug=args.debug, threaded=True)

if __name__ == "__main__":
    _udp_discovery_start()
    threading.Thread(target=_iot_push_watch, daemon=True).start()
    print("[iot-push] watcher started", file=sys.stderr, flush=True)
    main()
