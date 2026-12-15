# -*- coding: utf-8 -*-
"""
TG HELPER Web API Server - 桌面 GUI 功能全面 API 化（Web 界面专用）

- 复用 api_server.py 的全部 IoT/工具/记忆接口（设备/传感器/触发器/日志/工具执行）
- 新增 Web 界面所需接口：
    * 聊天 SSE 流式对话（独立 Agent，不干扰 PyQt 聊天区）
    * 人格列表 / 切换
    * 配置读取 / 更新（写回 ~/.agent_config.json）
    * 主题读写（保留主题系统）
    * 人格头像静态服务
    * Web 静态页面服务（web_ui/ 目录）

独立运行（与 PyQt 主界面并存，互不干扰）：
    python web_api_server.py            # 端口 5002
    python web_api_server.py --port 5003
"""
import argparse
import json
import os
import queue
import re
import subprocess
import sys
import threading
import time
import uuid
from collections import deque
from datetime import datetime

# 添加当前目录到路径
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# 复用 api_server 的 Flask app 与全部已有路由（IoT/工具/记忆/Agent 任务等）
from api_server import app, tools, memory, config, make_response
from config_manager import CONFIG_FILE, load_config
from flask import request, Response, stream_with_context, send_file, redirect

# ==================== 全局状态 ====================

_chat_lock = threading.Lock()          # 同时只允许一个聊天任务
_chat_stop_event = threading.Event()   # 停止当前聊天
_MULTI_AGENT = None
_MULTI_AGENT_LOCK = threading.Lock()

# 外部聊天（QQ/微信）事件总线：Web UI 打开时把消息同步到聊天区
_BOT_EVENT_LOCK = threading.Lock()
_BOT_EVENT_SEQ = 0
_BOT_EVENTS = deque(maxlen=200)
_BOT_SUBSCRIBERS = set()


def _publish_bot_event(kind, text, source="qq"):
    """线程安全地把 QQ/微信消息推送给所有打开的 Web UI。"""
    global _BOT_EVENT_SEQ
    text = str(text or "")
    if not text:
        return
    with _BOT_EVENT_LOCK:
        _BOT_EVENT_SEQ += 1
        ev = {"id": _BOT_EVENT_SEQ, "type": kind, "text": text,
              "source": source, "ts": time.time()}
        _BOT_EVENTS.append(ev)
        subs = list(_BOT_SUBSCRIBERS)
    for q in subs:
        try:
            q.put(ev)
        except Exception:
            pass
# 桥接服务（api_server）里运行的台灯/眼镜委托任务，通过同一个 SSE 通道显示到聊天区
try:
    import api_server as _as_chat
    _as_chat.set_chat_publisher(lambda kind, text, source: _publish_bot_event(kind, text, source))
except Exception as _chat_reg_err:
    print("[TG HELPER Web] 设备聊天事件桥接注册失败:", _chat_reg_err)

WEB_UI_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web_ui")
_bridge_tools = tools  # api_server 的 Tools 实例（工具执行/列表直接复用）

# 提问（ask_user）注册表：qid -> {"event": threading.Event, "answer": holder}
_ask_registry = {"lock": threading.Lock(), "pending": {}}

# 危险操作确认注册表：token -> {"event": threading.Event, "approved": bool}
_confirm_registry = {"lock": threading.Lock(), "pending": {}}


def _ask_web_confirmation(q, message, stop_evt, timeout=300):
    """把危险操作确认推给 Web 聊天流，并阻塞等待用户在页面点允许/拒绝。"""
    token = uuid.uuid4().hex
    event = threading.Event()
    box = {"event": event, "approved": False, "message": str(message)}
    with _confirm_registry["lock"]:
        _confirm_registry["pending"][token] = box
    q.put(("confirm", {"token": token, "message": str(message)}))
    deadline = time.time() + timeout
    try:
        while time.time() < deadline:
            if event.wait(0.5):
                break
            if stop_evt is not None and stop_evt.is_set():
                break
        return bool(box.get("approved"))
    finally:
        with _confirm_registry["lock"]:
            _confirm_registry["pending"].pop(token, None)

# ==================== 首启引导：依赖安装 / 部署 任务状态 ====================
# task_id -> {"type": "install"|"deploy", "logs": [...], "done": bool, "success": bool, "extra": dict}
_SETUP_TASKS = {}
_SETUP_TASKS_LOCK = threading.Lock()
_SETUP_TASK_SEQ = [0]

REQUIRED_PACKAGES = [
    "flask", "werkzeug", "pywebview",
    "requests", "paho-mqtt", "Pillow", "openai", "apscheduler", "watchdog",
    "pandas", "pydub", "moviepy", "edge-tts", "pyautogui", "pyserial",
    "python-docx", "beautifulsoup4", "yt-dlp", "reportlab", "gitpython",
    "websocket-client", "pyyaml", "chromadb", "sentence-transformers",
]


def _new_setup_task(task_type):
    with _SETUP_TASKS_LOCK:
        _SETUP_TASK_SEQ[0] += 1
        task_id = f"{task_type}_{_SETUP_TASK_SEQ[0]}"
        _SETUP_TASKS[task_id] = {"type": task_type, "logs": [], "done": False,
                                 "success": None, "extra": {}}
    return task_id


def _pip_install_multi(pkg, log):
    """多源安装单个包，返回是否成功"""
    python_exe = sys.executable
    sources = [
        "",
        "-i https://pypi.tuna.tsinghua.edu.cn/simple",
        "-i https://mirrors.aliyun.com/pypi/simple/",
    ]
    for src in sources:
        cmd = [python_exe, "-m", "pip", "install", pkg]
        if src:
            cmd += src.split()
        cmd += ["--quiet", "--disable-pip-version-check", "--no-input"]
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
            if r.returncode == 0:
                return True
            err = (r.stderr or r.stdout or "").strip()[-200:]
            if err:
                log(f"    {src or '默认源'}失败: {err}")
        except Exception as e:
            log(f"    {src or '默认源'}异常: {e}")
    return False


def _get_installed_pkgs():
    """返回已安装包名集合（小写）"""
    try:
        python_exe = sys.executable
        r = subprocess.run([python_exe, "-m", "pip", "list", "--format=freeze"],
                           capture_output=True, text=True, timeout=60)
        out = set()
        for line in r.stdout.splitlines():
            name = line.split("==")[0].strip().lower()
            if name:
                out.add(name)
        return out
    except Exception:
        return set()


def _get_missing_deps():
    installed = _get_installed_pkgs()
    return [p for p in REQUIRED_PACKAGES
            if p.lower() not in installed and p.lower().replace("-", "_") not in installed]

# ==================== 配置读写 ====================

# 允许 Web 编辑的配置字段（key -> 类型）
EDITABLE_CONFIG_KEYS = {
    "ai_api_key": str, "ai_base_url": str, "ai_model": str,
    "main_model_type": str, "sub_model_type": str, "local_model": str,
    "max_tokens": int, "temperature": float,
    "model_supports_thinking": bool, "deepseek_thinking_enabled": bool,
    "deepseek_reasoning_effort": str, "deepseek_context_window": int,
    "multimodal_enabled": bool, "multimodal_api_key": str,
    "multimodal_base_url": str, "multimodal_model": str,
    "multimodal_max_tokens": int, "multimodal_temperature": float,
    "email_smtp_server": str, "email_port": int, "email_user": str, "email_password": str,
    "google_api_key": str, "google_cse_id": str,
    "image_gen_provider": str, "image_gen_api_key": str,
    "image_gen_base_url": str, "image_gen_model": str, "image_gen_size": str,
    "cost_input_per_m": float, "cost_output_per_m": float, "cost_cache_per_m": float,
    "cost_currency": str,
    "video_tts_provider": str, "video_tts_api_key": str,
    "video_tts_base_url": str, "video_tts_model": str, "video_tts_voice": str,
    "qq_enabled": bool, "qq_websocket_url": str, "qq_bot_uin": str, "qq_whitelist": str,
    "qq_trigger_words": list,
    "qq_owner_id": str,
    "owner_address": str,
    "qq_show_workflow": bool,
    "qq_workflow_full": bool,
    "chat_wechat_enabled": bool, "chat_wechat_backend": str,
    "chat_wechat_port": int, "chat_wechat_whitelist": str,
    "chat_wechat_group_at": bool, "chat_wechat_triggers": list,
    "chat_wechat_bot_nicks": list, "chat_wechat_watch_mode": str,
    "chat_wechat_watch_skip": list, "chat_wechat_reply_private": bool,
    "chat_wechat_reply_max_chars": int,
    "chat_wechat_owner_ids": str,
    "chat_wechat_show_workflow": bool,
    "chat_wechat_workflow_full": bool,
    "whitelist_enabled": bool, "napcat_http_url": str, "napcat_access_token": str,
    "group_companion_enabled": bool, "group_companion_group_id": str,
    "group_companion_probability": int, "group_companion_voice": bool,
    "debug_mode": bool, "browser_safe_mode": bool, "browser_headful": bool,
    "show_ai_thinking": bool, "fun_mode_enabled": bool, "fun_mode_combined": bool,
    "auto_backup_short_term": bool, "multi_agent_enabled": bool,
    "inspector_enabled": bool, "inspector_interval": int,
    "inspector_startup_delay": int, "inspector_allow_qq": bool,
    "gui_theme": str, "current_personality": str,
    "tool_call_mode": str,
    "bridge_api_key": str, "bridge_code": str,
    "skills_dirs": list, "memory_dir": str, "personality_dir": str, "tasks_dir": str,
}


def _read_config_json(strict=False):
    """读取配置文件原始 dict。strict=True 时：文件存在但读/解析失败会抛异常，
    绝不静默返回 {} —— 否则保存时会把整份配置覆盖成只剩表单里的几个字段。"""
    try:
        if os.path.exists(CONFIG_FILE):
            with open(CONFIG_FILE, "r", encoding="utf-8") as f:
                data = json.load(f)
            if not isinstance(data, dict):
                raise ValueError("config is not a JSON object")
            return data
    except Exception:
        if strict:
            raise
        pass
    return {}


def _write_config_json(data):
    """写回配置文件：_write_config_json 采用原子写 + 跨进程锁，避免并发写把文件截断。"""
    from config_manager import _config_lock
    with _config_lock():
        tmp = CONFIG_FILE + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2, ensure_ascii=False)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, CONFIG_FILE)


def _cast_value(key, value):
    """按字段类型转换，转换失败返回 None"""
    typ = EDITABLE_CONFIG_KEYS.get(key)
    if typ is None:
        return None
    try:
        if typ is bool:
            if isinstance(value, bool):
                return value
            return str(value).strip().lower() in ("1", "true", "yes", "on")
        if typ is int:
            return int(float(value))
        if typ is float:
            return float(value)
        if typ is list:
            if isinstance(value, list):
                return value
            return [s.strip() for s in str(value).split(",") if s.strip()]
        return str(value)
    except Exception:
        return None


# ==================== Web 状态 ====================

@app.route("/api/web/state", methods=["GET"])
def web_state():
    """返回 Web 界面整体状态（版本/人格/模型/主题等）"""
    try:
        return make_response(True, {
            "version": getattr(config, "banben", "V0.2.6"),
            "persona": getattr(config, "current_personality", "TGAI"),
            "theme": getattr(config, "gui_theme", "darkly"),
            "model": config.ai_model,
            "base_url": config.ai_base_url,
            "main_model_type": getattr(config, "main_model_type", "cloud"),
            "local_model": getattr(config, "local_model", ""),
            "memory_dir": getattr(config, "memory_dir", "./memory"),
            "personality_dir": getattr(config, "personality_dir", "./AI人格"),
            "name": "TG HELPER",
        })
    except Exception as e:
        return make_response(False, error=str(e))


# ==================== 人格 ====================

def _scan_personas():
    """扫描人格目录，返回 [{name, avatar_url, prompt}]"""
    pdir = getattr(config, "personality_dir", "./AI人格")
    if not os.path.isdir(pdir):
        os.makedirs(pdir, exist_ok=True)
    result = []
    for item in sorted(os.listdir(pdir)):
        folder = os.path.join(pdir, item)
        if not os.path.isdir(folder):
            continue
        avatar_url = None
        for ext in (".jpg", ".jpeg", ".png"):
            if os.path.exists(os.path.join(folder, "avatar" + ext)):
                avatar_url = "/api/web/avatar?name=" + _urlencode(item)
                break
        prompt = ""
        prompt_file = os.path.join(folder, "人格提示词.txt")
        if os.path.exists(prompt_file):
            try:
                with open(prompt_file, "r", encoding="utf-8") as f:
                    prompt = f.read()
            except Exception:
                pass
        result.append({"name": item, "avatar": avatar_url, "prompt": prompt})
    return result


def _urlencode(s):
    from urllib.parse import quote
    return quote(s)


@app.route("/api/web/personas", methods=["GET"])
def web_personas():
    try:
        return make_response(True, {"personas": _scan_personas(),
                                    "current": getattr(config, "current_personality", "TGAI")})
    except Exception as e:
        return make_response(False, error=str(e))


@app.route("/api/web/persona/switch", methods=["POST"])
def web_persona_switch():
    """切换当前人格；可选同时保存人格提示词。

    请求体: {"name":"塔戈","prompt":"..."}（不传 prompt 则只切换）
    """
    data = request.get_json() or {}
    name = str(data.get("name", "")).strip()
    if not name:
        return make_response(False, error="缺少人格名称")
    if os.path.basename(name) != name or name in (".", ".."):
        return make_response(False, error="非法人格名称")
    pdir = getattr(config, "personality_dir", "./AI人格")
    folder = os.path.join(pdir, name)
    if not os.path.isdir(folder):
        return make_response(False, error=f"人格不存在: {name}")
    prompt_saved = False
    if "prompt" in data:
        try:
            with open(os.path.join(folder, "人格提示词.txt"), "w", encoding="utf-8") as f:
                f.write(str(data.get("prompt") or ""))
            prompt_saved = True
        except Exception as e:
            return make_response(False, error=f"保存人格提示词失败: {e}")
    cfg = _read_config_json()
    cfg["current_personality"] = name
    try:
        _write_config_json(cfg)
        # 同步内存中的 config 对象
        try:
            config.current_personality = name
        except Exception:
            pass
        return make_response(True, {"persona": name, "prompt_saved": prompt_saved})
    except Exception as e:
        return make_response(False, error=f"切换人格失败: {e}")


@app.route("/api/web/avatar", methods=["GET"])
def web_avatar():
    """返回人格头像图片（?name=塔戈）"""
    name = request.args.get("name", "")
    if not name:
        return "", 404
    pdir = getattr(config, "personality_dir", "./AI人格")
    for ext in (".jpg", ".jpeg", ".png"):
        fp = os.path.join(pdir, name, "avatar" + ext)
        if os.path.exists(fp):
            from flask import send_from_directory
            return send_from_directory(os.path.dirname(fp), os.path.basename(fp))
    # 无头像：返回默认 TGAI 图标
    default_icon = os.path.join(os.path.dirname(os.path.abspath(__file__)), "icon", "TGAI.png")
    if os.path.exists(default_icon):
        return send_file(default_icon, mimetype="image/png")
    return "", 404


# ==================== 配置 ====================

@app.route("/api/web/config", methods=["GET"])
def web_config_get():
    """返回 Web 可编辑的全部配置（total_cost_usd 只读返回供显示）"""
    raw = _read_config_json()
    out = {}
    for key in EDITABLE_CONFIG_KEYS:
        out[key] = raw.get(key, getattr(config, key, ""))
    out["total_cost_usd"] = raw.get("total_cost_usd", getattr(config, "total_cost_usd", 0.0))
    return make_response(True, {"config": out})


@app.route("/api/web/config", methods=["POST"])
def web_config_set():
    """更新配置（部分更新，写回 ~/.agent_config.json）"""
    global _web_skill_mgr
    data = request.get_json() or {}
    updates = data.get("config")
    if not isinstance(updates, dict):
        return make_response(False, error="缺少 config 字段")
    try:
        cfg = _read_config_json(strict=True)   # 读失败直接报错，不能覆盖整份配置
    except Exception as e:
        return make_response(False, error=f"配置文件读取失败，已取消保存（避免覆盖）：{e}")
    applied = {}
    for key, value in updates.items():
        if key not in EDITABLE_CONFIG_KEYS:
            continue
        casted = _cast_value(key, value)
        if casted is None and value is not None:
            continue
        cfg[key] = casted
        applied[key] = casted
        # 同步内存 config 对象（同进程后续读取生效）
        try:
            setattr(config, key, casted)
        except Exception:
            pass
    if "skills_dirs" in applied:
        # 技能目录变更后重建缓存，否则列表/生成仍用旧目录
        _web_skill_mgr = None
    try:
        _write_config_json(cfg)
        return make_response(True, {"applied": applied})
    except Exception as e:
        return make_response(False, error=f"保存配置失败: {e}")


@app.route("/api/web/theme", methods=["GET", "POST"])
def web_theme():
    """主题读写（保留主题系统：darkly/cyborg/vapor/solar/superhero=深色，其余=浅色）"""
    if request.method == "GET":
        return make_response(True, {"theme": getattr(config, "gui_theme", "darkly"),
                                    "dark_themes": ["darkly", "cyborg", "vapor", "solar", "superhero", "dark"]})
    data = request.get_json() or {}
    theme = str(data.get("theme", "")).strip()
    if not theme:
        return make_response(False, error="缺少 theme")
    try:
        cfg = _read_config_json(strict=True)
    except Exception as e:
        return make_response(False, error=f"配置文件读取失败，已取消保存：{e}")
    cfg["gui_theme"] = theme
    try:
        _write_config_json(cfg)
        config.gui_theme = theme
        return make_response(True, {"theme": theme})
    except Exception as e:
        return make_response(False, error=f"保存主题失败: {e}")


# ==================== 聊天软件对接（QQ / 微信机器人）状态 ====================
# 运行实例由后续启动逻辑赋值（QQ=QQBotHandler，微信=OneBot 服务端）
_qq_bot_handler = None
_wechat_onebot = None
_QQ_BOT_LOCK = threading.Lock()
_WECHAT_LOCK = threading.Lock()


def _apply_qq_profile():
    """恢复旧版行为：QQ 机器人启动后同步当前人格头像/昵称。"""
    try:
        import requests
        pdir = getattr(config, "personality_dir", "./AI人格")
        name = getattr(config, "current_personality", "TGAI")
        folder = os.path.join(pdir, name)
        avatar = None
        for ext in (".jpg", ".jpeg", ".png"):
            p = os.path.join(folder, "avatar" + ext)
            if os.path.isfile(p):
                avatar = os.path.abspath(p)
                break
        base = str(getattr(config, "napcat_http_url", "") or "").rstrip("/")
        if not base:
            return
        headers = {}
        token = getattr(config, "napcat_access_token", "")
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if avatar:
            try:
                requests.post(base + "/set_qq_avatar", json={"file": avatar},
                              headers=headers, timeout=10)
            except Exception as e:
                print(f"[QQ] 设置头像失败: {e}")
        try:
            requests.post(base + "/set_qq_profile", json={"nickname": str(name)},
                          headers=headers, timeout=10)
        except Exception as e:
            print(f"[QQ] 设置昵称失败: {e}")
    except Exception as e:
        print(f"[QQ] 同步资料失败: {e}")


def _ensure_qq_bot_running():
    """按配置启动 QQBotHandler（Web 版补上的旧 GUI 自动启动逻辑）。"""
    global _qq_bot_handler
    with _QQ_BOT_LOCK:
        if _qq_bot_handler is not None and getattr(_qq_bot_handler, "running", False):
            return True
        cfg = _read_config_json()
        if not bool(cfg.get("qq_enabled", False)):
            return False
        try:
            from chatbot_web_bridge import WebChatBotAdapter
            from qq_bot import QQBotHandler

            adapter = WebChatBotAdapter(
                event_callback=lambda kind, text: _publish_bot_event(kind, text, "qq")
            )
            handler = QQBotHandler(
                adapter,
                cfg.get("qq_websocket_url", "ws://127.0.0.1:3001"),
                cfg.get("qq_bot_uin", ""),
                cfg.get("qq_whitelist", ""),
            )
            handler.start()
            _qq_bot_handler = handler
            threading.Thread(target=_apply_qq_profile, daemon=True).start()
            print(f"[QQ机器人] 已启动，连接 {cfg.get('qq_websocket_url', '')}")
            return True
        except Exception as e:
            print(f"[QQ机器人] 启动失败: {e}")
            return False


def _stop_qq_bot():
    global _qq_bot_handler
    with _QQ_BOT_LOCK:
        if _qq_bot_handler is not None:
            try:
                _qq_bot_handler.stop()
            except Exception:
                pass
            _qq_bot_handler = None


def _get_wechat_backend():
    cfg = _read_config_json()
    backend = str(cfg.get("chat_wechat_backend", "wechatauto") or "wechatauto").lower()
    if backend == "onebot":
        import wechat_onebot as mod
    else:
        import wechat_wechatauto as mod
    mod.set_event_callback(
        lambda kind, text: _publish_bot_event(kind, text, "wechat")
    )
    return mod, backend


def _ensure_wechat_running():
    """按配置启动微信机器人（wechatauto 默认 / OneBot 可选）。"""
    global _wechat_onebot
    with _WECHAT_LOCK:
        cfg = _read_config_json()
        if not bool(cfg.get("chat_wechat_enabled", False)):
            return False
        try:
            mod, backend = _get_wechat_backend()
            _wechat_onebot = mod
            port = int(cfg.get("chat_wechat_port", 19777) or 19777)
            ok = mod.start(port)
            if ok:
                if backend == "wechatauto":
                    print("[微信机器人] wechatauto 已启动（后台解密数据库/轮询）")
                else:
                    print(f"[微信机器人] OneBot 已启动，监听 127.0.0.1:{port}")
            else:
                print("[微信机器人] 启动失败")
            return bool(ok)
        except Exception as e:
            print(f"[微信机器人] 启动失败: {e}")
            return False


def _stop_wechat():
    global _wechat_onebot
    with _WECHAT_LOCK:
        if _wechat_onebot is not None:
            try:
                _wechat_onebot.stop()
            except Exception:
                pass
            _wechat_onebot = None


@app.route("/api/web/chatbots/status", methods=["GET"])
def web_chatbots_status():
    """QQ / 微信机器人连接状态"""
    try:
        cfg = _read_config_json()
        qq_enabled = bool(cfg.get("qq_enabled", False))
        wx_enabled = bool(cfg.get("chat_wechat_enabled", False))
        qq_run = bool(_qq_bot_handler and getattr(_qq_bot_handler, "running", False))
        qq_conn = False
        try:
            sock = getattr(getattr(_qq_bot_handler, "ws", None), "sock", None)
            qq_conn = bool(qq_run and sock and getattr(sock, "connected", False))
        except Exception:
            qq_conn = False
        wx_run = bool(_wechat_onebot and _wechat_onebot.is_running())
        wx_conn = bool(_wechat_onebot and _wechat_onebot.is_connected())
        wx_backend = str(cfg.get("chat_wechat_backend", "wechatauto") or "wechatauto")
        wx_extra = {}
        try:
            if _wechat_onebot is not None and hasattr(_wechat_onebot, "get_status"):
                wx_extra = dict(_wechat_onebot.get_status() or {})
        except Exception:
            wx_extra = {}
        return make_response(True, {
            "qq": {
                "enabled": qq_enabled,
                "running": qq_run,
                "connected": qq_conn,
                "url": cfg.get("qq_websocket_url", ""),
            },
            "wechat": {
                "enabled": wx_enabled,
                "running": wx_run,
                "connected": wx_conn,
                "port": int(cfg.get("chat_wechat_port", 19777) or 19777),
                "backend": wx_backend,
                "error": wx_extra.get("error", ""),
                "chats": wx_extra.get("chats", 0),
            },
        })
    except Exception as e:
        return make_response(False, error=f"查询机器人状态失败: {e}")


@app.route("/api/web/chatbots/qq/start", methods=["POST"])
def web_chatbots_qq_start():
    """启动 QQ 机器人（配置 qq_enabled 为前提）。"""
    ok = _ensure_qq_bot_running()
    return make_response(ok, {"running": bool(_qq_bot_handler and getattr(_qq_bot_handler, "running", False))},
                         error=None if ok else "QQ 机器人未启用或启动失败")


@app.route("/api/web/chatbots/qq/stop", methods=["POST"])
def web_chatbots_qq_stop():
    """停止 QQ 机器人。"""
    _stop_qq_bot()
    return make_response(True, {"running": False})


@app.route("/api/web/chatbots/wechat/start", methods=["POST"])
def web_chatbots_wechat_start():
    """启动微信机器人（wechatauto 或 OneBot）"""
    try:
        cfg = _read_config_json()
        port = int(cfg.get("chat_wechat_port", 19777) or 19777)
        global _wechat_onebot
        mod, backend = _get_wechat_backend()
        _wechat_onebot = mod
        ok = mod.start(port)
        return make_response(ok, {"running": ok, "port": port, "backend": backend},
                             error=None if ok else "微信机器人启动失败")
    except Exception as e:
        return make_response(False, error=f"启动微信机器人失败: {e}")


@app.route("/api/web/chatbots/wechat/stop", methods=["POST"])
def web_chatbots_wechat_stop():
    """停止微信机器人（两种后端都停）"""
    try:
        _stop_wechat()
        return make_response(True, {"running": False})
    except Exception as e:
        return make_response(False, error=f"停止微信机器人失败: {e}")


# ==================== 设备管理补充（新增/删除，控制复用 api_server） ====================

@app.route("/api/web/devices", methods=["POST"])
def web_device_add():
    """新增设备
    请求体: {"name":"灯","device_type":"bool","protocol":"mqtt","params":{...},"on_msg":"ON","off_msg":"OFF","presets":[...]}"""
    data = request.get_json() or {}
    if not data.get("name") or not data.get("device_type") or not data.get("protocol"):
        return make_response(False, error="缺少 name / device_type / protocol")
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.add_device(data)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="设备添加失败（可能已存在）")
    except Exception as e:
        return make_response(False, error=f"添加设备异常: {e}")


@app.route("/api/web/devices/<name>", methods=["DELETE"])
def web_device_delete(name):
    """删除设备"""
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.remove_device(name)
        if ok:
            try:
                import tgos_hub
                tgos_hub.gateway_forget_device(name)   # 同步清掉网关文件夹里的非 TGOS 归属
            except Exception:
                pass
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="设备不存在")
    except Exception as e:
        return make_response(False, error=f"删除设备异常: {e}")


@app.route("/api/web/servers/status", methods=["GET"])
def web_servers_status():
    """内置 MQTT/TCP 服务器运行状态"""
    try:
        from builtin_servers import mqtt_manager, tcp_manager
        return make_response(True, {
            "mqtt": {
                "running": bool(getattr(mqtt_manager, "running", False)),
                "port": getattr(mqtt_manager, "port", getattr(config, "iot_mqtt_port", 1883)),
            },
            "tcp": {
                "running": bool(getattr(tcp_manager, "running", False)),
                "port": getattr(tcp_manager, "port", 8888),
            },
        })
    except Exception as e:
        return make_response(False, error=f"查询服务器状态失败: {e}")


# ==================== 智能家居（迁移自 PyQt6 TG HOME：设备/传感器/触发器/MQTT/日志/主动智能） ====================

_MQTT_SUB = None          # MQTT 订阅客户端（懒初始化，单例）
_MQTT_SUB_LOCK = threading.Lock()
_INSPECTOR = None         # 主动智能巡检器（懒初始化，单例）
_INSPECTOR_LOCK = threading.Lock()
_SCHED_AI_LOCK = threading.Lock()


class _MQTTSubClient:
    """MQTT 客户端订阅面板：连接代理、订阅主题、收集消息（paho 线程驱动）"""
    def __init__(self):
        self._client = None
        self._running = False
        self._host = "127.0.0.1"
        self._port = 1883
        self._lock = threading.Lock()
        self._topics = []       # [{"topic": "...", "qos": 0}]
        self._messages = []     # [{"ts": "...", "topic": "...", "payload": "..."}] 最多 300
        self._max_msgs = 300
        self._error = ""
        self._load_topics()

    def _load_topics(self):
        try:
            cfg = load_config()
            self._topics = cfg.get("iot_mqtt_sub_topics") or []
        except Exception:
            self._topics = []

    def _save_topics(self):
        try:
            from config_manager import update_config
            update_config({"iot_mqtt_sub_topics": self._topics})
        except Exception:
            pass

    def connect(self, host, port, user="", pwd=""):
        try:
            import paho.mqtt.client as mqtt
        except ImportError:
            try:
                from IOT_manager import IOTManager
                if not IOTManager._ensure_mqtt_library():
                    return "paho-mqtt 安装失败，请手动 pip install paho-mqtt"
                import paho.mqtt.client as mqtt
            except Exception as e:
                return f"paho-mqtt 不可用: {e}"
        with self._lock:
            self.disconnect()
            self._host = host or "127.0.0.1"
            self._port = int(port or 1883)
            client = mqtt.Client()
            if user:
                client.username_pw_set(user, pwd or "")
            client.on_connect = self._on_connect
            client.on_message = self._on_message
            client.on_disconnect = self._on_disconnect
            try:
                client.connect_async(self._host, self._port, 30)
                client.loop_start()
                self._client = client
                self._running = True
                self._error = ""
                for t in self._topics:
                    client.subscribe(t["topic"], int(t.get("qos", 0) or 0))
                return ""
            except Exception as e:
                self._running = False
                self._error = str(e)
                return f"连接失败: {e}"

    def disconnect(self):
        with self._lock:
            c, self._client = self._client, None
            self._running = False
            if c:
                try:
                    c.loop_stop()
                    c.disconnect()
                except Exception:
                    pass

    def _on_connect(self, client, userdata, flags, rc):
        if rc == 0:
            for t in self._topics:
                try:
                    client.subscribe(t["topic"], int(t.get("qos", 0) or 0))
                except Exception:
                    pass
        else:
            self._error = f"MQTT 连接失败，返回码 {rc}"

    def _on_message(self, client, userdata, msg):
        from datetime import datetime
        with self._lock:
            self._messages.append({
                "ts": datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
                "topic": msg.topic,
                "payload": (msg.payload or b"").decode("utf-8", "replace"),
            })
            if len(self._messages) > self._max_msgs:
                self._messages = self._messages[-self._max_msgs:]

    def _on_disconnect(self, client, userdata, rc):
        self._running = False

    def add_topic(self, topic, qos=0):
        topic = str(topic or "").strip()
        if not topic:
            return False
        with self._lock:
            if any(t["topic"] == topic for t in self._topics):
                return False
            self._topics.append({"topic": topic, "qos": int(qos or 0)})
            self._save_topics()
            c = self._client
            if c and self._running:
                try:
                    c.subscribe(topic, int(qos or 0))
                except Exception:
                    pass
        return True

    def remove_topic(self, topic):
        with self._lock:
            self._topics = [t for t in self._topics if t["topic"] != topic]
            self._save_topics()
            c = self._client
            if c and self._running:
                try:
                    c.unsubscribe(topic)
                except Exception:
                    pass
        return True

    def clear_messages(self):
        with self._lock:
            self._messages = []

    def status(self):
        with self._lock:
            return {
                "running": bool(self._running and self._client),
                "host": self._host,
                "port": self._port,
                "topics": list(self._topics),
                "messages": list(self._messages[-100:]),
                "error": self._error,
            }


def _get_mqtt_sub():
    global _MQTT_SUB
    with _MQTT_SUB_LOCK:
        if _MQTT_SUB is None:
            _MQTT_SUB = _MQTTSubClient()
        return _MQTT_SUB


def _inspector_ai_callback(prompt, reply_callback):
    """巡检的 AI 处理：独立线程用完整 Agent 工作流（可调用工具）执行，避免与聊天实例冲突"""
    def _work():
        try:
            from agent import AIAgent
            from config import AgentConfig
            from memory import Memory
            from tools import Tools
            from skill_manager import SkillManager
            cfg = AgentConfig()
            mem = Memory(cfg.memory_dir, persona_name=cfg.current_personality)
            tls = Tools(mem, confirm_callback=lambda m: True,
                        output_callback=lambda s: None, task_scheduler=None, gui=None)
            if not bool(getattr(cfg, "inspector_allow_qq", False)):
                def _block_external(*_args, **_kwargs):
                    return "ERROR: 巡检自动外发已关闭（设置→通用→允许巡检结果自动发到 QQ/微信）"
                for _name in ("send_to", "send_qq_file", "send_wechat_message",
                              "send_wechat_image", "send_wechat_file"):
                    try:
                        setattr(tls, _name, _block_external)
                    except Exception:
                        pass
            skm = SkillManager(getattr(cfg, "skills_dirs", ["./skills"]))
            ag = AIAgent(cfg, mem, tls, skill_manager=skm)
            ag.system_output_callback = lambda s: None
            ag.run(prompt)
            if reply_callback:
                reply_callback("巡检分析完成")
        except Exception as e:
            print(f"[巡检] AI 处理失败: {e}")
    threading.Thread(target=_work, daemon=True).start()


def _get_inspector():
    global _INSPECTOR
    with _INSPECTOR_LOCK:
        if _INSPECTOR is None:
            from smart_inspector import SmartInspector
            _INSPECTOR = SmartInspector()
            _INSPECTOR.set_ai_callback(_inspector_ai_callback)
        return _INSPECTOR


# ── 设备（完整列表 / 更新 / 控制） ──
@app.route("/api/web/devices", methods=["GET"])
def web_devices_list_full():
    """设备完整列表（含 params/presets/on_msg/off_msg/notes/icon）"""
    try:
        from IOT_manager import iot_manager
        return make_response(True, {"devices": [d.to_dict() for d in iot_manager.devices.values()]})
    except Exception as e:
        return make_response(False, error=f"查询设备失败: {e}")


@app.route("/api/web/devices/<name>", methods=["PUT"])
def web_device_update(name):
    """更新设备配置（支持 new_name 改名）"""
    data = request.get_json() or {}
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.update_device(name, data)
        if ok and data.get("new_name") and data.get("new_name") != name:
            try:
                import tgos_hub
                tgos_hub.gateway_rename_device(name, data.get("new_name"))
            except Exception:
                pass
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="设备不存在或名称冲突")
    except Exception as e:
        return make_response(False, error=f"更新设备失败: {e}")


@app.route("/api/web/devices/<name>/control", methods=["POST"])
def web_device_control(name):
    """控制设备：{"command": "on"/"off"}（布尔）或预设名/自由指令（复杂）"""
    data = request.get_json() or {}
    command = str(data.get("command") or "").strip()
    if not command:
        return make_response(False, error="缺少 command")
    try:
        from IOT_manager import iot_manager
        dev = iot_manager.get_device(name)
        if not dev:
            return make_response(False, error=f"设备 '{name}' 不存在")
        result = iot_manager.send_to_device(name, command)
        return make_response(True, {"result": result})
    except Exception as e:
        return make_response(False, error=f"控制设备失败: {e}")


# ── 传感器 ──
# ==================== TGOS 设备（入网/绑定/控制） ====================

@app.route("/api/web/iot/tgos/scan", methods=["GET"])
def tgos_scan():
    import tgos_hub
    try:
        devs = tgos_hub.scan()
    except Exception as exc:
        return make_response(False, error="扫描失败: %s" % str(exc)[:120])
    return make_response(True, data={"devices": devs})


@app.route("/api/web/iot/tgos/join", methods=["POST"])
def tgos_join():
    import tgos_hub
    body = request.get_json(silent=True) or {}
    ip = str(body.get("ip") or "").strip()
    if not ip:
        return make_response(False, error="缺少 ip")
    ack = tgos_hub.join(ip)
    if not ack:
        return make_response(False, error="设备未回应入职通知（可能不在同一网段或已离线）")
    return make_response(True, data=ack)


@app.route("/api/web/iot/tgos/bind", methods=["POST"])
def tgos_bind():
    import tgos_hub
    body = request.get_json(silent=True) or {}
    ip = str(body.get("ip") or "").strip()
    if not ip:
        return make_response(False, error="缺少 ip")
    ok, result = tgos_hub.bind(ip, body.get("key") or None)
    if not ok:
        return make_response(False, error=str(result))
    return make_response(True, data=result)


@app.route("/api/web/iot/tgos/devices", methods=["GET"])
def tgos_devices():
    import tgos_hub
    try:
        devs = tgos_hub.devices()
    except Exception as exc:
        return make_response(False, error="读取失败: %s" % str(exc)[:120])
    return make_response(True, data={
        "devices": devs,
        "gateways": [d for d in devs if d.get("kind") == "gateway"],
    })


@app.route("/api/web/iot/tgos/state", methods=["POST"])
def tgos_state():
    import tgos_hub
    body = request.get_json(silent=True) or {}
    ip = str(body.get("ip") or "").strip()
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    name = str(body.get("name") or "").strip()
    if gateway_ip and name:
        return make_response(True, data=tgos_hub.state(ip, name=name, gateway_ip=gateway_ip))
    if not ip:
        return make_response(False, error="缺少 ip（网关子设备请传 gateway_ip + name）")
    return make_response(True, data=tgos_hub.state(ip))


@app.route("/api/web/iot/tgos/cmd", methods=["POST"])
def tgos_cmd():
    import tgos_hub
    body = request.get_json(silent=True) or {}
    ip = str(body.get("ip") or "").strip()
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    name = str(body.get("name") or "").strip()
    cmd = str(body.get("cmd") or "").strip()
    if not cmd or (not ip and not (gateway_ip and name)):
        return make_response(False, error="缺少 ip（或 gateway_ip + name）或 cmd")
    if gateway_ip and name:
        res = tgos_hub.command(ip, cmd, name=name, gateway_ip=gateway_ip)
    else:
        res = tgos_hub.command(ip, cmd)
    if isinstance(res, dict) and res.get("ok"):
        return make_response(True, data=res)
    return make_response(False, data=res, error=str(res)[:160])


@app.route("/api/web/iot/tgos/unbind", methods=["POST"])
def tgos_unbind():
    import tgos_hub
    body = request.get_json(silent=True) or {}
    ip = str(body.get("ip") or "").strip()
    if not ip:
        return make_response(False, error="缺少 ip")
    tgos_hub.unbind(ip)
    return make_response(True, data={"ip": ip})


# ---- TGOS 网关（N1） ----

@app.route("/api/web/iot/tgos/adopt", methods=["POST"])
def tgos_adopt():
    """把扫描到的设备交给网关 N1：N1 自己 join+bind 并保管密钥，电脑删除其直连记录。"""
    import tgos_hub
    body = request.get_json(silent=True) or {}
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    ip = str(body.get("ip") or "").strip()
    if not gateway_ip or not ip:
        return make_response(False, error="缺少 gateway_ip 或 ip")
    ok, result = tgos_hub.gateway_adopt(gateway_ip, ip)
    if not ok:
        return make_response(False, error=str(result))
    return make_response(True, data=result)


@app.route("/api/web/iot/tgos/gateway/refresh", methods=["POST"])
def tgos_gateway_refresh():
    import tgos_hub
    body = request.get_json(silent=True) or {}
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    if not gateway_ip:
        return make_response(False, error="缺少 gateway_ip")
    ok, result = tgos_hub.gateway_refresh(gateway_ip)
    if not ok:
        return make_response(False, error=str(result))
    return make_response(True, data=result)


@app.route("/api/web/iot/tgos/gateway/remove", methods=["POST"])
def tgos_gateway_remove():
    import tgos_hub
    body = request.get_json(silent=True) or {}
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    name = str(body.get("name") or "").strip()
    if not gateway_ip or not name:
        return make_response(False, error="缺少 gateway_ip 或 name")
    ok, result = tgos_hub.gateway_remove(gateway_ip, name)
    if not ok:
        return make_response(False, error=str(result))
    return make_response(True, data=result)


@app.route("/api/web/iot/tgos/gateway/release", methods=["POST"])
def tgos_gateway_release():
    """把网关子设备交回电脑直接管辖（TG Home 文件夹面板里拖出设备卡片）。"""
    import tgos_hub
    body = request.get_json(silent=True) or {}
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    name = str(body.get("name") or "").strip()
    if not gateway_ip or not name:
        return make_response(False, error="缺少 gateway_ip 或 name")
    ok, result = tgos_hub.gateway_release(gateway_ip, name)
    if not ok:
        return make_response(False, error=str(result))
    return make_response(True, data=result)


@app.route("/api/web/iot/tgos/gateway/attach", methods=["POST"])
def tgos_gateway_attach():
    """把非 TGOS 设备真正迁到 N1：N1 保存设备 JSON 并按协议执行；TGH 删除本地设备。"""
    import tgos_hub
    from IOT_manager import iot_manager
    body = request.get_json(silent=True) or {}
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    name = str(body.get("name") or "").strip()
    if not gateway_ip or not name:
        return make_response(False, error="缺少 gateway_ip 或 name")
    dev = iot_manager.get_device(name)
    if dev is None:
        return make_response(False, error="设备不存在: %s" % name)
    if getattr(dev, "protocol", "") == "tgos":
        return make_response(False, error="TGOS 设备请用 adopt 交给网关")
    ok, result = tgos_hub.gateway_attach(gateway_ip, name)
    if not ok:
        return make_response(False, error=str(result))
    return make_response(True, data=result)


@app.route("/api/web/iot/tgos/gateway/detach", methods=["POST"])
def tgos_gateway_detach():
    """兼容旧接口：等价于 gateway/release（N1 返回原 JSON，TGH 恢复本地设备）。"""
    import tgos_hub
    body = request.get_json(silent=True) or {}
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    name = str(body.get("name") or "").strip()
    if not gateway_ip or not name:
        return make_response(False, error="缺少 gateway_ip 或 name")
    ok, result = tgos_hub.gateway_detach(gateway_ip, name)
    if not ok:
        return make_response(False, error=str(result))
    return make_response(True, data=result)


@app.route("/api/internal/gateway/execute", methods=["POST"])
def internal_gateway_execute():
    """N1 回调执行接口：serial（COM 口在电脑）/MQTT（TGH 常配 localhost broker）等
    N1 无法直接触达的协议，由 N1 保存配置并路由，电脑按原协议代发。"""
    from IOT_manager import iot_manager
    body = request.get_json(silent=True) or {}
    expected = ""
    try:
        from config_manager import load_config
        expected = str(load_config().get("bridge_api_key") or "")
    except Exception:
        expected = ""
    if expected and str(body.get("key") or "") != expected:
        return Response(json.dumps({"ok": 0, "error": "bad bridge key"}, ensure_ascii=False),
                        status=403, mimetype="application/json")
    dev = body.get("device") if isinstance(body.get("device"), dict) else {}
    proto = str(dev.get("protocol") or "").strip()
    params = dev.get("params") if isinstance(dev.get("params"), dict) else {}
    msg = str(body.get("msg") or "")
    try:
        if proto == "udp":
            result = iot_manager._send_udp(params.get("ip"), params.get("port"), msg)
        elif proto == "tcp":
            result = iot_manager._send_tcp(params.get("ip"), params.get("port"), msg)
        elif proto == "mqtt":
            result = iot_manager._send_mqtt(params.get("topic"), msg, params)
        elif proto == "serial":
            result = iot_manager._send_serial(params.get("port"), params.get("baud"), msg)
        else:
            result = "不支持的协议: %s" % proto
    except Exception as exc:
        result = "发送失败: %s" % str(exc)[:120]
    low = str(result).lower()
    ok = not any(x in low for x in ("失败", "failed", "错误", "error", "unavailable", "无法", "不可用", "不支持"))
    out = {"ok": 1 if ok else 0, "result": str(result)}
    if not ok:
        out["error"] = str(result)
    return Response(json.dumps(out, ensure_ascii=False), status=200, mimetype="application/json")


@app.route("/api/web/iot/tgos/route", methods=["POST"])
def tgos_route():
    """按「网关 + 设备名 + 指令」控制子设备（PC/AI 不需要子设备 IP）。"""
    import tgos_hub
    body = request.get_json(silent=True) or {}
    gateway_ip = str(body.get("gateway_ip") or "").strip()
    name = str(body.get("name") or "").strip()
    cmd = str(body.get("cmd") or "").strip()
    if not gateway_ip or not name or not cmd:
        return make_response(False, error="缺少 gateway_ip / name / cmd")
    res = tgos_hub.gateway_route(gateway_ip, name, cmd)
    if isinstance(res, dict) and res.get("ok"):
        return make_response(True, data=res)
    return make_response(False, data=res, error=str(res)[:160])


@app.route("/api/web/sensors", methods=["GET"])
def web_sensors_list():
    try:
        from IOT_manager import iot_manager
        return make_response(True, {"sensors": iot_manager.get_sensors()})
    except Exception as e:
        return make_response(False, error=f"查询传感器失败: {e}")


@app.route("/api/web/sensors", methods=["POST"])
def web_sensor_add():
    data = request.get_json() or {}
    if not data.get("name") or not data.get("protocol"):
        return make_response(False, error="缺少 name / protocol")
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.add_sensor(data)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="添加失败（可能已存在）")
    except Exception as e:
        return make_response(False, error=f"添加传感器异常: {e}")


@app.route("/api/web/sensors/<name>", methods=["DELETE"])
def web_sensor_delete(name):
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.remove_sensor(name)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="传感器不存在")
    except Exception as e:
        return make_response(False, error=f"删除传感器异常: {e}")


# ── 触发器 ──
@app.route("/api/web/triggers", methods=["GET"])
def web_triggers_list():
    try:
        from IOT_manager import iot_manager
        return make_response(True, {"triggers": iot_manager.get_triggers()})
    except Exception as e:
        return make_response(False, error=f"查询触发器失败: {e}")


@app.route("/api/web/triggers", methods=["POST"])
def web_trigger_add():
    data = request.get_json() or {}
    if not data.get("name") or not data.get("sensor_name"):
        return make_response(False, error="缺少 name / sensor_name")
    data.setdefault("tasks", [])
    data.setdefault("enabled", True)
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.add_trigger(data)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="添加失败（可能已存在）")
    except Exception as e:
        return make_response(False, error=f"添加触发器异常: {e}")


@app.route("/api/web/triggers/<name>", methods=["PUT"])
def web_trigger_update(name):
    """更新触发器（含任务列表/启停/改名）"""
    data = request.get_json() or {}
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.update_trigger(name, data)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="触发器不存在或名称冲突")
    except Exception as e:
        return make_response(False, error=f"更新触发器失败: {e}")


@app.route("/api/web/triggers/<name>", methods=["DELETE"])
def web_trigger_delete(name):
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.remove_trigger(name)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="触发器不存在")
    except Exception as e:
        return make_response(False, error=f"删除触发器异常: {e}")


@app.route("/api/web/triggers/<name>/toggle", methods=["POST"])
def web_trigger_toggle(name):
    """切换触发器启停：{"enabled": true/false}"""
    data = request.get_json() or {}
    enabled = bool(data.get("enabled"))
    try:
        from IOT_manager import iot_manager
        ok = iot_manager.update_trigger(name, {"enabled": enabled})
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="触发器不存在")
    except Exception as e:
        return make_response(False, error=f"切换触发器失败: {e}")


# ── MQTT（代理启停 + 订阅面板） ──
@app.route("/api/web/servers/mqtt/start", methods=["POST"])
def web_mqtt_broker_start():
    """启动内置 Mosquitto 代理"""
    data = request.get_json() or {}
    try:
        from builtin_servers import mqtt_manager
        port = int(data.get("port") or getattr(mqtt_manager, "port", 1883))
        user = str(data.get("username") or "")
        pwd = str(data.get("password") or "")
        ok = mqtt_manager.start(port=port, username=user, password=pwd)
        if not ok:
            return make_response(False, error="MQTT 代理启动失败：Mosquitto 未安装或安装未完成")
        time.sleep(0.3)
        if not bool(getattr(mqtt_manager, "running", False)):
            return make_response(False, error="MQTT 代理进程未保持运行（请检查 Mosquitto 安装）")
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"启动 MQTT 代理失败: {e}")


@app.route("/api/web/servers/mqtt/stop", methods=["POST"])
def web_mqtt_broker_stop():
    try:
        from builtin_servers import mqtt_manager
        mqtt_manager.stop()
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"停止 MQTT 代理失败: {e}")


@app.route("/api/web/servers/tcp/start", methods=["POST"])
def web_tcp_server_start():
    """启动内置 TCP 服务器"""
    data = request.get_json() or {}
    try:
        from builtin_servers import tcp_manager
        port = int(data.get("port") or getattr(tcp_manager, "port", 8888))
        ok = tcp_manager.start(port=port)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="TCP 服务器启动失败（端口可能被占用）")
    except Exception as e:
        return make_response(False, error=f"启动 TCP 服务器失败: {e}")


@app.route("/api/web/servers/tcp/stop", methods=["POST"])
def web_tcp_server_stop():
    try:
        from builtin_servers import tcp_manager
        tcp_manager.stop()
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"停止 TCP 服务器失败: {e}")


@app.route("/api/web/mqtt/sub/status", methods=["GET"])
def web_mqtt_sub_status():
    try:
        return make_response(True, _get_mqtt_sub().status())
    except Exception as e:
        return make_response(False, error=f"查询 MQTT 订阅状态失败: {e}")


@app.route("/api/web/mqtt/sub/connect", methods=["POST"])
def web_mqtt_sub_connect():
    """连接 MQTT 代理并订阅主题：{"host":..., "port":..., "username":..., "password":...}"""
    data = request.get_json() or {}
    try:
        err = _get_mqtt_sub().connect(
            str(data.get("host") or "127.0.0.1"),
            int(data.get("port") or 1883),
            str(data.get("username") or ""),
            str(data.get("password") or ""),
        )
        return make_response(True, {"ok": not err, "error": err}) if err else make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"连接 MQTT 失败: {e}")


@app.route("/api/web/mqtt/sub/disconnect", methods=["POST"])
def web_mqtt_sub_disconnect():
    try:
        _get_mqtt_sub().disconnect()
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"断开 MQTT 失败: {e}")


@app.route("/api/web/mqtt/sub/topics", methods=["POST"])
def web_mqtt_sub_add_topic():
    data = request.get_json() or {}
    topic = str(data.get("topic") or "").strip()
    if not topic:
        return make_response(False, error="缺少 topic")
    try:
        ok = _get_mqtt_sub().add_topic(topic, int(data.get("qos") or 0))
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="主题已存在")
    except Exception as e:
        return make_response(False, error=f"添加主题失败: {e}")


@app.route("/api/web/mqtt/sub/topics/<path:topic>", methods=["DELETE"])
def web_mqtt_sub_del_topic(topic):
    try:
        _get_mqtt_sub().remove_topic(topic)
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"删除主题失败: {e}")


@app.route("/api/web/mqtt/sub/messages/clear", methods=["POST"])
def web_mqtt_sub_clear():
    try:
        _get_mqtt_sub().clear_messages()
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"清空消息失败: {e}")


# ── 日志 ──
@app.route("/api/web/iot/logs", methods=["GET"])
def web_iot_logs():
    try:
        from iot_logger import iot_logger
        limit = int(request.args.get("limit") or 200)
        return make_response(True, {"logs": iot_logger.get_logs(limit=limit)})
    except Exception as e:
        return make_response(False, error=f"查询日志失败: {e}")


@app.route("/api/web/iot/logs/clear", methods=["POST"])
def web_iot_logs_clear():
    try:
        from iot_logger import iot_logger
        iot_logger.clear_logs()
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"清空日志失败: {e}")


# ── 主动智能（巡检器） ──
@app.route("/api/web/inspector", methods=["GET"])
def web_inspector_status():
    try:
        ins = _get_inspector()
        return make_response(True, {
            "running": bool(getattr(ins, "_running", False)),
            "interval": getattr(ins, "_interval_seconds", 3600),
            "startup_delay": getattr(ins, "_startup_delay_seconds", 600),
            "allow_qq": bool(getattr(config, "inspector_allow_qq", False)),
            "last_inspection": str(getattr(ins, "_last_inspection_time", "") or ""),
        })
    except Exception as e:
        return make_response(False, error=f"查询巡检状态失败: {e}")


@app.route("/api/web/inspector", methods=["POST"])
def web_inspector_config():
    """配置巡检：{"interval": 秒, "running": true/false}"""
    data = request.get_json() or {}
    try:
        ins = _get_inspector()
        if "startup_delay" in data:
            ins.set_startup_delay(max(0, int(data["startup_delay"] or 0)))
        if "interval" in data:
            ins.set_interval(max(10, int(data["interval"] or 3600)))
        if "running" in data:
            if data["running"] and not ins._running:
                ins.start()
            elif not data["running"] and ins._running:
                ins.stop()
        return make_response(True, {
            "running": bool(ins._running),
            "interval": getattr(ins, "_interval_seconds", 3600),
        })
    except Exception as e:
        return make_response(False, error=f"配置巡检失败: {e}")


@app.route("/api/web/inspector/run", methods=["POST"])
def web_inspector_run():
    """手动触发一次巡检"""
    try:
        _get_inspector().trigger_inspection("manual")
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"触发巡检失败: {e}")


@app.route("/api/web/open_folder", methods=["POST"])
def web_open_folder():
    """用系统资源管理器打开文件夹: {"path": "./AI人格"}"""
    data = request.get_json() or {}
    path = str(data.get("path", "")).strip() or "."
    if not os.path.isdir(path):
        os.makedirs(path, exist_ok=True)
    try:
        os.startfile(os.path.abspath(path))
        return make_response(True, {"opened": os.path.abspath(path)})
    except Exception as e:
        return make_response(False, error=f"打开文件夹失败: {e}")


# ---- AI 生成（技能/插件）与插件翻译 ----

def _web_llm_call(prompt, system=None):
    """直接调用配置的 LLM（OpenAI 兼容），返回文本"""
    from openai import OpenAI
    client = OpenAI(api_key=config.ai_api_key, base_url=config.ai_base_url, timeout=300.0)
    messages = []
    if system:
        messages.append({"role": "system", "content": system})
    messages.append({"role": "user", "content": prompt})
    kwargs = dict(model=config.ai_model, messages=messages, temperature=0.7, max_tokens=8000)
    r = client.chat.completions.create(**kwargs)
    return r.choices[0].message.content or ""


def _extract_json_block(text):
    """从 LLM 响应中提取 JSON 对象（含兜底提取）"""
    try:
        return json.loads(text)
    except Exception:
        pass
    stack = []
    start = -1
    for i, ch in enumerate(text):
        if ch == '{':
            if not stack:
                start = i
            stack.append('{')
        elif ch == '}':
            if stack:
                stack.pop()
                if not stack and start != -1:
                    try:
                        return json.loads(text[start:i + 1])
                    except Exception:
                        return None
    return None


@app.route("/api/web/skills/generate", methods=["POST"])
def web_skill_generate():
    """AI 生成技能: {"prompt": "技能描述"}"""
    import re as _re
    data = request.get_json() or {}
    prompt = str(data.get("prompt", "")).strip()
    if not prompt:
        return make_response(False, error="请输入技能描述")
    try:
        dirs = getattr(config, "skills_dirs", ["./skills"]) or ["./skills"]
        target_dir = dirs[0]
        os.makedirs(target_dir, exist_ok=True)
        ai_prompt = f"""请根据以下用户需求生成一个完整的 Skill（技能包）。
用户需求: {prompt}
Skill格式要求:
- 必须是一个文件夹，名称根据需求自动生成（英文小写，用连字符连接）
- 文件夹内必须包含一个 SKILL.md 文件，该文件包含YAML frontmatter（元数据）和正文。
- YAML frontmatter 格式示例：
  ---
  name: skill-name
  description: 简短描述
  version: 1.0.0
  author: AI生成
  allowed-tools: []
  ---
- 正文部分用Markdown格式详细说明技能的使用方法、注意事项等。
- 可能还需要包含 scripts/ 目录和示例脚本（可选）。
- 如果技能需要 API Key、端口等敏感信息，请在技能文件夹中包含一个 config.json 文件。
请直接输出一个严格的、合法的JSON对象，不要包含任何其他解释文字。输出格式：
{{"folder_name": "生成的文件夹名", "skill_md_content": "完整的SKILL.md内容", "config_json_content": "config.json内容(可选)", "scripts": [{{"filename": "脚本名", "content": "脚本内容"}}]}}"""
        response = _web_llm_call(ai_prompt)
        data = _extract_json_block(response)
        if not data:
            return make_response(False, error="AI 返回内容无法解析为 JSON")
        folder_name = str(data.get("folder_name", "")).strip() or _re.sub(r'[^a-z0-9-]', '', prompt.lower().replace(' ', '-'))[:30]
        skill_path = os.path.join(target_dir, folder_name)
        os.makedirs(skill_path, exist_ok=True)
        with open(os.path.join(skill_path, "SKILL.md"), "w", encoding="utf-8") as f:
            f.write(data.get("skill_md_content", "# " + folder_name))
        cfg_json = data.get("config_json_content")
        if cfg_json:
            with open(os.path.join(skill_path, "config.json"), "w", encoding="utf-8") as f:
                f.write(cfg_json)
        for script in (data.get("scripts") or []):
            if script.get("filename"):
                sdir = os.path.join(skill_path, "scripts")
                os.makedirs(sdir, exist_ok=True)
                with open(os.path.join(sdir, script["filename"]), "w", encoding="utf-8") as f:
                    f.write(script.get("content", ""))
        return make_response(True, {"folder": folder_name, "path": skill_path, "message": f"✅ Skill '{folder_name}' 已生成"})
    except Exception as e:
        return make_response(False, error=f"生成技能失败: {e}")


@app.route("/api/web/plugins/generate", methods=["POST"])
def web_plugin_generate():
    """AI 生成插件: {"description": "插件描述"}"""
    import re as _re
    data = request.get_json() or {}
    desc = str(data.get("description", "")).strip()
    if not desc:
        return make_response(False, error="请输入插件描述")
    try:
        template = """请根据以下用户需求生成一个完整的 TG HELPER PluginV2 插件。
需求: {description}
【重要】你必须严格按照以下格式输出，先输出 plugin.json 的内容（用 ```json 代码块包裹），再输出 main.py 的内容（用 ```python 代码块包裹）。不要输出任何额外的解释。
plugin.json 示例：
{{
    "id": "com.example.myplugin",
    "name": "我的插件",
    "version": "1.0.0",
    "description": "插件描述",
    "capabilities": ["ui.display"],
    "permissions": ["ui.display"],
    "entry_point": "main.py"
}}
main.py 示例：
from plugin_v2 import PluginV2, HostAPI, SystemEvents

class MyPlugin(PluginV2):
    def get_manifest(self):
        return {{
            "id": "com.example.myplugin",
            "name": "我的插件",
            "version": "1.0.0",
            "description": "插件描述",
            "capabilities": ["ui.display"],
            "permissions": ["ui.display"],
            "entry_point": "main.py"
        }}

    def on_load(self, host_api: HostAPI):
        host_api.ui.display_message("插件已加载！")

请直接输出两个代码块。"""
        response = _web_llm_call(template.replace("{description}", desc),
                                 system="你是一个专业的 Python 开发者，擅长为 TG HELPER 平台编写 PluginV2 插件。")
        plugin_json_str = None
        jm = _re.search(r'```json\s*([\s\S]*?)\s*```', response)
        if jm:
            plugin_json_str = jm.group(1).strip()
        if not plugin_json_str:
            data = _extract_json_block(response)
            if data and data.get("id"):
                plugin_json_str = json.dumps(data, ensure_ascii=False, indent=2)
        pm = _re.search(r'```python\s*([\s\S]*?)\s*```', response)
        main_py = pm.group(1).strip() if pm else None
        if not main_py:
            blocks = _re.findall(r'```(?:\w+)?\s*([\s\S]*?)\s*```', response)
            for b in blocks:
                if 'PluginV2' in b or 'from plugin_v2 import' in b:
                    main_py = b.strip()
                    break
        if not plugin_json_str or not main_py:
            return make_response(False, error="AI 输出缺少 plugin.json 或 main.py")
        try:
            manifest = json.loads(plugin_json_str)
        except Exception:
            manifest = None
        if not manifest:
            return make_response(False, error="plugin.json 解析失败")
        plugin_dir = os.path.join(".", "plugins", manifest.get("id", "myplugin"))
        os.makedirs(plugin_dir, exist_ok=True)
        with open(os.path.join(plugin_dir, "plugin.json"), "w", encoding="utf-8") as f:
            json.dump(manifest, f, ensure_ascii=False, indent=2)
        with open(os.path.join(plugin_dir, "main.py"), "w", encoding="utf-8") as f:
            f.write(main_py)
        try:
            _get_plugin_mgr().load_plugin(plugin_dir)
        except Exception as e:
            print(f"[Web] 加载新生成插件失败: {e}")
        return make_response(True, {"name": manifest.get("name"), "id": manifest.get("id"),
                                    "path": plugin_dir, "message": f"✅ 插件 '{manifest.get('name')}' 已生成并加载"})
    except Exception as e:
        return make_response(False, error=f"生成插件失败: {e}")


@app.route("/api/web/plugins/translate", methods=["POST"])
def web_plugin_translate():
    """AI 翻译外部插件: {"path": "插件目录", "source_type": "openclaw"/"xiaoli"}"""
    data = request.get_json() or {}
    path = str(data.get("path", "")).strip()
    source_type = str(data.get("source_type", "")).strip().lower()
    if not path or not os.path.isdir(path):
        return make_response(False, error="插件路径无效")
    if source_type not in ("openclaw", "xiaoli"):
        return make_response(False, error="source_type 需为 openclaw 或 xiaoli")
    try:
        if source_type == "openclaw":
            from plugin_v2.adapters.openclaw_adapter import OpenClawAdapter
            adapter = OpenClawAdapter(path)
        else:
            from plugin_v2.adapters.xiaoli_adapter import XiaoliAdapter
            adapter = XiaoliAdapter(path)
        from plugin_v2.converter.ai_converter import AIConverter
        converter = AIConverter(_web_llm_call)
        code = converter.convert_openclaw(adapter) if source_type == "openclaw" else converter.convert_xiaoli(adapter)
        if not code:
            return make_response(False, error="AI 转换失败或代码未通过安全检查")
        import re as _re
        name = getattr(adapter, "plugin_name", None) or os.path.basename(path)
        plugin_id = "com.tg." + _re.sub(r'[^a-z0-9-]', '', str(name).lower().replace(' ', '-'))[:30]
        plugin_dir = os.path.join(".", "plugins", plugin_id)
        os.makedirs(plugin_dir, exist_ok=True)
        manifest = {"id": plugin_id, "name": str(name), "version": "1.0.0",
                    "description": f"由 AI 从 {source_type} 插件翻译", "capabilities": ["ui.display"],
                    "permissions": ["ui.display"], "entry_point": "main.py"}
        with open(os.path.join(plugin_dir, "plugin.json"), "w", encoding="utf-8") as f:
            json.dump(manifest, f, ensure_ascii=False, indent=2)
        with open(os.path.join(plugin_dir, "main.py"), "w", encoding="utf-8") as f:
            f.write(code)
        try:
            _get_plugin_mgr().load_plugin(plugin_dir)
        except Exception as e:
            print(f"[Web] 加载翻译插件失败: {e}")
        return make_response(True, {"name": str(name), "path": plugin_dir, "message": f"✅ 插件已翻译并加载到 {plugin_dir}"})
    except Exception as e:
        return make_response(False, error=f"翻译插件失败: {e}")


# ==================== 记忆管理 ====================

def _persona_memory_files(persona):
    """返回指定人格的记忆文件路径列表 [(标签, 路径)]"""
    pdir = os.path.join(getattr(config, "memory_dir", "./memory"), persona)
    files = [
        ("short_term", "短期记忆.txt"),
        ("long_term", "长期记忆.txt"),
        ("summary", "对话摘要.txt"),
        ("core", "MEMORY.md"),
    ]
    return [(tag, os.path.join(pdir, fname)) for tag, fname in files]


@app.route("/api/web/memory/info", methods=["GET"])
def web_memory_info():
    """返回记忆目录与当前人格记忆文件信息（用于前端展示确切路径）"""
    try:
        md = os.path.abspath(getattr(config, "memory_dir", "./memory"))
        persona = request.args.get("persona") or getattr(config, "current_personality", "TGAI")
        files = []
        for tag, fname in (("short_term", "短期记忆.txt"), ("long_term", "长期记忆.txt"),
                           ("summary", "对话摘要.txt"), ("core", "MEMORY.md")):
            fp = os.path.join(md, persona, fname)
            size = os.path.getsize(fp) if os.path.isfile(fp) else 0
            files.append({"tag": tag, "name": fname, "path": os.path.abspath(fp), "size": size})
        return make_response(True, {"memory_dir": md, "persona": persona, "files": files})
    except Exception as e:
        return make_response(False, error=str(e))


@app.route("/api/web/memory", methods=["GET"])
def web_memory_get():
    """读取指定人格的记忆内容: ?persona=TGAI"""
    persona = request.args.get("persona") or getattr(config, "current_personality", "TGAI")
    result = {"persona": persona, "files": {}}
    for tag, fp in _persona_memory_files(persona):
        content = ""
        if os.path.exists(fp):
            try:
                with open(fp, "r", encoding="utf-8", errors="replace") as f:
                    content = f.read()
            except Exception:
                content = ""
        result["files"][tag] = content
    return make_response(True, result)


@app.route("/api/web/memory/clear_short", methods=["POST"])
def web_memory_clear_short():
    """清空指定人格的短期记忆: {"persona": "TGAI"}"""
    from memory import Memory
    data = request.get_json() or {}
    persona = str(data.get("persona", "")).strip() or getattr(config, "current_personality", "TGAI")
    try:
        mem = Memory(config.memory_dir, persona_name=persona)
        mem.clear_short_term()
        try:
            mem.shutdown()
        except Exception:
            pass
        return make_response(True, {"persona": persona})
    except Exception as e:
        return make_response(False, error=f"清空短期记忆失败: {e}")


@app.route("/api/web/memory/open", methods=["POST"])
def web_memory_open():
    """用系统默认编辑器打开记忆文件: {"persona":"TGAI","file":"long_term"}"""
    data = request.get_json() or {}
    persona = str(data.get("persona", "")).strip() or getattr(config, "current_personality", "TGAI")
    file_key = str(data.get("file", "")).strip()
    tag_map = {"short_term": "短期记忆.txt", "long_term": "长期记忆.txt",
               "summary": "对话摘要.txt", "core": "MEMORY.md"}
    fname = tag_map.get(file_key)
    if not fname:
        return make_response(False, error="未知文件类型")
    fp = os.path.join(getattr(config, "memory_dir", "./memory"), persona, fname)
    if not os.path.exists(fp):
        try:
            os.makedirs(os.path.dirname(fp), exist_ok=True)
            with open(fp, "w", encoding="utf-8") as f:
                f.write("")
        except Exception:
            pass
    try:
        os.startfile(fp)
        return make_response(True, {"opened": fp})
    except Exception as e:
        return make_response(False, error=f"打开文件失败: {e}")


# ==================== 配置导入/导出/重置 ====================

@app.route("/api/web/config/export", methods=["GET"])
def web_config_export():
    """导出完整配置文件内容"""
    try:
        cfg = _read_config_json()
        return make_response(True, {"config": cfg})
    except Exception as e:
        return make_response(False, error=f"导出失败: {e}")


@app.route("/api/web/config/import", methods=["POST"])
def web_config_import():
    """导入完整配置文件（覆盖）: {"config": {...}}"""
    data = request.get_json() or {}
    new_cfg = data.get("config")
    if not isinstance(new_cfg, dict):
        return make_response(False, error="缺少 config 字段")
    try:
        # 合并而非全量覆盖，保留不可编辑字段
        old = _read_config_json()
        old.update(new_cfg)
        _write_config_json(old)
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"导入失败: {e}")


@app.route("/api/web/config/reset", methods=["POST"])
def web_config_reset():
    """重置 AI 配置（删除配置文件，下次启动进入配置向导）"""
    try:
        if os.path.exists(CONFIG_FILE):
            os.remove(CONFIG_FILE)
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"重置失败: {e}")


@app.route("/api/web/config/tool_confirmation", methods=["GET"])
def web_tool_confirm_get():
    """读取危险操作确认配置"""
    tc = getattr(config, "tool_confirmation", {}) or {}
    return make_response(True, {"tool_confirmation": tc})


@app.route("/api/web/config/tool_confirmation", methods=["POST"])
def web_tool_confirm_set():
    """更新危险操作确认配置: {"tool_confirmation": {"delete_file": true}}"""
    data = request.get_json() or {}
    tc = data.get("tool_confirmation")
    if not isinstance(tc, dict):
        return make_response(False, error="缺少 tool_confirmation")
    cfg = _read_config_json()
    cur = cfg.get("tool_confirmation", {})
    for k, v in tc.items():
        cur[k] = bool(v)
    cfg["tool_confirmation"] = cur
    try:
        _write_config_json(cfg)
        try:
            config.tool_confirmation = cur
        except Exception:
            pass
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"保存失败: {e}")


# ==================== 桥接服务启停（5001） ====================

_web_bridge_server = None


@app.route("/api/web/bridge/status", methods=["GET"])
def web_bridge_status():
    """桥接服务（5001）运行状态"""
    global _web_bridge_server
    running = _web_bridge_server is not None
    return make_response(True, {"running": running})


@app.route("/api/web/bridge/start", methods=["POST"])
def web_bridge_start():
    """进程内启动 5001 桥接服务（复用 api_server.app）"""
    global _web_bridge_server
    if _web_bridge_server is not None:
        return make_response(True, {"running": True})
    try:
        import api_server as _as
        from werkzeug.serving import make_server
        _as.API_KEY = getattr(config, "bridge_api_key", "") or ""
        _as.BRIDGE_CODE = getattr(config, "bridge_code", "") or ""
        _web_bridge_server = make_server("0.0.0.0", 5001, _as.app, threaded=True)
        # Broadcast discovery lives with the bridge: the phone and the glasses find the computer without being told
        # its address, and their announcements keep the client table current.
        try:
            _as._udp_discovery_start()
        except Exception as _udp_exc:
            print(f"[TG HELPER Web] 广播发现启动失败: {_udp_exc}")
        threading.Thread(target=_web_bridge_server.serve_forever, daemon=True).start()
        return make_response(True, {"running": True})
    except Exception as e:
        return make_response(False, error=f"启动桥接服务失败: {e}")


@app.route("/api/web/bridge/stop", methods=["POST"])
def web_bridge_stop():
    """停止 5001 桥接服务"""
    global _web_bridge_server
    if _web_bridge_server is not None:
        try:
            _web_bridge_server.shutdown()
        except Exception:
            pass
        _web_bridge_server = None
    return make_response(True, {"running": False})


# ==================== 高级功能（技能/插件/任务/模型/硬件/多Agent） ====================
# 延迟初始化（避免 import 副作用），首次请求时创建

_web_mgr_lock = threading.Lock()
_web_skill_mgr = None
_web_plugin_mgr = None
_web_task_sched = None
_web_local_models = None
_web_hw_mgr = None


def _get_skill_mgr():
    global _web_skill_mgr
    with _web_mgr_lock:
        if _web_skill_mgr is None:
            from skill_manager import SkillManager
            _web_skill_mgr = SkillManager(getattr(config, "skills_dirs", ["./skills"]))
        return _web_skill_mgr


def _get_plugin_mgr():
    global _web_plugin_mgr
    with _web_mgr_lock:
        if _web_plugin_mgr is None:
            from plugin_v2 import PluginManagerV2
            _web_plugin_mgr = PluginManagerV2()
            _web_plugin_mgr.set_memory_instance(memory)
            _web_plugin_mgr.set_tools_instance(tools)
            _web_plugin_mgr.set_config_instance(config)
            _web_plugin_mgr.load_all_plugins()
        return _web_plugin_mgr


def _run_scheduled_ai(message):
    """定时任务触发后真正交给 AI 执行；不再只写日志。"""
    if not _SCHED_AI_LOCK.acquire(blocking=False):
        print("[定时任务] 上一次任务还在执行，本次跳过")
        return
    try:
        from agent import AIAgent
        from config import AgentConfig
        from memory import Memory
        from skill_manager import SkillManager
        from tools import Tools
        cfg = AgentConfig()
        mem = Memory(cfg.memory_dir, persona_name=getattr(cfg, "current_personality", "TGAI"))
        tls = Tools(mem, confirm_callback=lambda _m: False,
                    output_callback=lambda _s: None, task_scheduler=None, gui=None)
        agent = AIAgent(cfg, mem, tls,
                        skill_manager=SkillManager(getattr(cfg, "skills_dirs", ["./skills"])))
        agent.access_role = "owner"
        agent.input_source = "定时任务"
        agent.output_target = "定时任务"
        agent.personality_prompt = ((agent.personality_prompt or "") + "\n\n"
            "【定时任务硬规则】任务以【定时任务…】开头时，必须实际调用工具执行，"
            "不能只回复“我先查看/我会先查看”；未调用任何工具就结束视为失败。"
            "群聊任务第一步必须调用 list_qq_chats / list_wechat_chats，"
            "并带 with_activity=True 获取每个群最新时间；"
            "随后只对最新消息在 2 小时内的群调用 read_qq_chat_history / read_wechat_chat_history。")
        # 在 Web 聊天框里像手动输入一样显示任务和 AI 输出
        _first_line = str(message or "").strip().splitlines()[0][:240] if str(message or "").strip() else "定时任务"
        _publish_bot_event("task_user", f"⏰ {_first_line}", "定时任务")

        def _task_output(text):
            s = str(text or "")
            s = re.sub(r"```[\s\S]*?```", "", s)
            s = s.replace("**", "").replace("__", "").replace("`", "")
            s = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", s)
            s = re.sub(r"(?m)^\s{0,3}#{1,6}\s*", "", s)
            if s.strip():
                _publish_bot_event("task_ai", s, "定时任务")

        agent.output_callback = _task_output
        try:
            agent.run(message)
            # 兜底：群聊任务如果只回了“我先查看”而没有任何工具调用，强制再执行一轮
            if "群聊" in str(message) and not getattr(agent, "_completed_steps", None):
                _publish_bot_event("task_ai", "（上一轮没有实际调用工具，正在重试）", "定时任务")
                agent.run("你上一轮没有实际调用任何工具，只回复了计划。现在立即调用 "
                          "list_qq_chats 和 list_wechat_chats，然后调用 "
                          "read_qq_chat_history / read_wechat_chat_history 读取消息；"
                          "不要只回复计划，没有工具结果不得结束。")
        finally:
            try:
                mem.shutdown()
            except Exception:
                pass
    except Exception as e:
        print(f"[定时任务] AI执行失败: {e}")
        try:
            _publish_bot_event("task_ai", f"❌ 定时任务执行失败：{e}", "定时任务")
        except Exception:
            pass
    finally:
        _SCHED_AI_LOCK.release()


def _get_task_sched():
    global _web_task_sched
    with _web_mgr_lock:
        if _web_task_sched is None:
            from task_scheduler import TaskScheduler

            def _on_trigger(message):
                print(f"[定时任务] 触发: {message[:200]}")
                try:
                    from iot_logger import iot_logger
                    iot_logger.log("定时任务", message[:500])
                except Exception:
                    pass
                threading.Thread(target=_run_scheduled_ai, args=(message,),
                                 daemon=True, name="scheduled-ai").start()

            _web_task_sched = TaskScheduler(
                config_dir=getattr(config, "tasks_dir", "./config"),
                on_task_trigger=_on_trigger,
            )
            _web_task_sched.start()
        return _web_task_sched


def _get_local_models():
    global _web_local_models
    with _web_mgr_lock:
        if _web_local_models is None:
            from local_model_manager import LocalModelManager
            _web_local_models = LocalModelManager()
        return _web_local_models


def _get_hw_mgr():
    global _web_hw_mgr
    with _web_mgr_lock:
        if _web_hw_mgr is None:
            from ai_hardware.hardware_manager import AIHardwareManager
            _web_hw_mgr = AIHardwareManager()
        return _web_hw_mgr


# ---- 技能管理 ----

@app.route("/api/web/skills", methods=["GET"])
def web_skills_list():
    try:
        skills = _get_skill_mgr().get_skill_metadata()
        return make_response(True, {"skills": skills})
    except Exception as e:
        return make_response(False, error=f"加载技能失败: {e}")


@app.route("/api/web/skills/<name>", methods=["GET"])
def web_skill_detail(name):
    try:
        content = _get_skill_mgr().load_skill_content(name)
        if content is None:
            return make_response(False, error="技能不存在")
        return make_response(True, {"name": name, "content": content})
    except Exception as e:
        return make_response(False, error=f"读取技能失败: {e}")


@app.route("/api/web/skills/<name>/execute", methods=["POST"])
def web_skill_execute(name):
    """执行技能脚本: {"script": "main.py", "args": ["--x"]}"""
    data = request.get_json() or {}
    script = str(data.get("script", "")).strip()
    args = data.get("args") or []
    if not script:
        return make_response(False, error="缺少 script")
    try:
        skill = _get_skill_mgr().get_skill(name)
        if not skill:
            return make_response(False, error="技能不存在")
        result = skill.execute_script(script, args)
        return make_response(True, {"result": result})
    except Exception as e:
        return make_response(False, error=f"执行技能失败: {e}")


# ---- 插件管理 ----

@app.route("/api/web/plugins", methods=["GET"])
def web_plugins_list():
    try:
        plugins = _get_plugin_mgr().get_all_plugins_info()
        brief = [{
            "id": p["id"], "name": p["name"], "version": p["version"],
            "description": p["description"], "enabled": p["enabled"], "source": p["source"],
        } for p in plugins]
        return make_response(True, {"plugins": brief})
    except Exception as e:
        return make_response(False, error=f"加载插件失败: {e}")


@app.route("/api/web/plugins/<plugin_id>/action", methods=["POST"])
def web_plugin_action(plugin_id):
    """插件操作: {"action": "enable"|"disable"|"reload"|"unload"}"""
    data = request.get_json() or {}
    action = str(data.get("action", "")).strip()
    try:
        mgr = _get_plugin_mgr()
        if action == "enable":
            ok = mgr.enable_plugin(plugin_id)
        elif action == "disable":
            ok = mgr.disable_plugin(plugin_id)
        elif action == "reload":
            ok = mgr.reload_plugin(plugin_id)
        elif action == "unload":
            ok = mgr.unload_plugin(plugin_id)
        else:
            return make_response(False, error="未知操作")
        return make_response(True, {"ok": ok, "action": action})
    except Exception as e:
        return make_response(False, error=f"插件操作失败: {e}")


# ---- 定时任务 ----

@app.route("/api/web/tasks", methods=["GET"])
def web_tasks_list():
    try:
        return make_response(True, {"tasks": _get_task_sched().get_tasks()})
    except Exception as e:
        return make_response(False, error=f"加载任务失败: {e}")


@app.route("/api/web/tasks", methods=["POST"])
def web_tasks_add():
    """新增定时任务: {"message":"...","trigger":"interval","trigger_args":{"seconds":60}}"""
    data = request.get_json() or {}
    if not data.get("message"):
        return make_response(False, error="缺少 message")
    try:
        task_id = _get_task_sched().add_task(data)
        return make_response(True, {"task_id": task_id})
    except Exception as e:
        return make_response(False, error=f"添加任务失败: {e}")


@app.route("/api/web/tasks/<task_id>", methods=["DELETE"])
def web_tasks_delete(task_id):
    try:
        _get_task_sched().remove_task(task_id)
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"删除任务失败: {e}")


@app.route("/api/web/tasks/<task_id>/toggle", methods=["POST"])
def web_tasks_toggle(task_id):
    """启停任务: {"enabled": true}"""
    data = request.get_json() or {}
    enabled = bool(data.get("enabled"))
    try:
        sched = _get_task_sched()
        tasks = sched.get_tasks()
        if not any(t.get("id") == task_id for t in tasks):
            return make_response(False, error="任务不存在")
        sched.update_task(task_id, {"enabled": enabled})
        return make_response(True, {"ok": True, "enabled": enabled})
    except Exception as e:
        return make_response(False, error=f"切换任务失败: {e}")


# ---- 本地模型 ----

@app.route("/api/web/models", methods=["GET"])
def web_models_list():
    try:
        models = _get_local_models().get_all_models()
        return make_response(True, {"models": models})
    except Exception as e:
        return make_response(False, error=f"加载模型失败: {e}")


@app.route("/api/web/models", methods=["POST"])
def web_models_add():
    """登记本地模型: {"name":"qwen","path":"C:/models/qwen.TG"}"""
    data = request.get_json() or {}
    name = str(data.get("name", "")).strip()
    path = str(data.get("path", "")).strip()
    if not name or not path:
        return make_response(False, error="缺少 name / path")
    try:
        _get_local_models().add_model(name, path)
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"添加模型失败: {e}")


@app.route("/api/web/models/<name>", methods=["DELETE"])
def web_models_delete(name):
    try:
        ok = _get_local_models().remove_model(name)
        return make_response(True, {"ok": ok}) if ok else make_response(False, error="模型不存在")
    except Exception as e:
        return make_response(False, error=f"删除模型失败: {e}")


@app.route("/api/web/models/ollama", methods=["GET"])
def web_ollama_list():
    """列出本机 Ollama 已安装模型"""
    try:
        import subprocess
        r = subprocess.run(["ollama", "list"], capture_output=True, text=True, timeout=15)
        if r.returncode != 0:
            return make_response(True, {"models": [], "installed": False})
        lines = r.stdout.strip().splitlines()
        names = [ln.split()[0] for ln in lines[1:] if ln.strip()][:50]
        return make_response(True, {"models": names, "installed": True})
    except Exception:
        return make_response(True, {"models": [], "installed": False})


# ---- 多 Agent ----

@app.route("/api/web/multiagent", methods=["GET", "POST"])
def web_multiagent():
    """多 Agent 配置读写"""
    if request.method == "GET":
        return make_response(True, {
            "enabled": bool(getattr(config, "multi_agent_enabled", False)),
            "running": _MULTI_AGENT is not None and bool(getattr(_MULTI_AGENT, "is_running", False)),
            "ready": _MULTI_AGENT is not None,
            "planner": getattr(config, "multi_agent_planner_persona", "TGAI"),
            "worker": getattr(config, "multi_agent_worker_persona", "艾依"),
            "reviewer": getattr(config, "multi_agent_reviewer_persona", "塔戈"),
        })
    data = request.get_json() or {}
    if bool(data.get("enabled")):
        _p = str(data.get("planner") or "").strip()
        _w = str(data.get("worker") or "").strip()
        _r = str(data.get("reviewer") or "").strip()
        if not _p or not _w or not _r:
            return make_response(False, error="三个 Agent 的人格都不能为空")
        if len({_p, _w, _r}) < 3:
            return make_response(False, error="三个 Agent 的人格必须各不相同")
    cfg = _read_config_json()
    for key, val in (("multi_agent_enabled", bool(data.get("enabled"))),
                     ("multi_agent_planner_persona", data.get("planner")),
                     ("multi_agent_worker_persona", data.get("worker")),
                     ("multi_agent_reviewer_persona", data.get("reviewer"))):
        if val is not None:
            cfg[key] = val
            try:
                setattr(config, key, val)
            except Exception:
                pass
    try:
        _write_config_json(cfg)
        ok, err = _configure_multi_agent()
        return make_response(ok, {"ok": ok, "ready": _MULTI_AGENT is not None}, error=err)
    except Exception as e:
        return make_response(False, error=f"保存多Agent配置失败: {e}")


# ---- AI 硬件 ----

@app.route("/api/web/hardware", methods=["GET"])
def web_hardware():
    """AI 硬件（机器人/眼镜/TTS/STT）状态"""
    try:
        hw = _get_hw_mgr()
        return make_response(True, {
            "robot": {
                "connected": bool(getattr(hw, "is_robot_connected", False)),
                "ip": getattr(hw, "robot_ip", ""),
                "port": getattr(hw, "robot_port", 81),
            },
            "glasses": {
                "connected": bool(getattr(hw, "is_glasses_connected", False)),
            },
            "tts_available": True,
            "stt_configured": bool(getattr(hw, "stt_api_key", "")),
            "wake_word": getattr(hw, "wake_word", "TGAI"),
            "listening": bool(getattr(hw, "is_listening", False)),
        })
    except Exception as e:
        return make_response(False, error=f"查询硬件状态失败: {e}")


@app.route("/api/web/hardware/connect", methods=["POST"])
def web_hardware_connect():
    """连接机器人/眼镜: {"device":"robot"|"glasses","ip":"...","port":81}"""
    data = request.get_json() or {}
    device = str(data.get("device", "")).strip()
    try:
        hw = _get_hw_mgr()
        if device == "robot":
            ok = hw.connect_robot(str(data.get("ip") or "").strip() or None,
                                  int(data.get("port") or 81))
        elif device == "glasses":
            # 眼镜是客户端：它自己发心跳登记，PC 既不能也不需要按 IP 去连它。
            return make_response(False, error="眼镜为客户端模式：请用 /api/clients 查看，"
                                               "它连上后会自动登记（无需按 IP 连接）")
        else:
            return make_response(False, error="device 必须是 robot 或 glasses")
        return make_response(bool(ok), {"connected": bool(ok)},
                             error=None if ok else "连接失败（设备未响应）")
    except Exception as e:
        return make_response(False, error=f"连接硬件失败: {e}")


@app.route("/api/web/hardware/disconnect", methods=["POST"])
def web_hardware_disconnect():
    data = request.get_json() or {}
    device = str(data.get("device", "")).strip()
    try:
        hw = _get_hw_mgr()
        if device == "robot":
            hw.disconnect_robot()
        elif device == "glasses":
            hw.disconnect_glasses()
        elif device == "all":
            hw.disconnect_all()
        else:
            return make_response(False, error="device 必须是 robot、glasses 或 all")
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"断开硬件失败: {e}")


@app.route("/api/web/hardware/send", methods=["POST"])
def web_hardware_send():
    """发送文本/动作: {"device":"robot"|"glasses","text":"...","action":"..."}"""
    data = request.get_json() or {}
    device = str(data.get("device", "")).strip()
    text = str(data.get("text") or "").strip()
    action = str(data.get("action") or "").strip()
    try:
        hw = _get_hw_mgr()
        if action:
            hw.perform_action(action)
            return make_response(True, {"ok": True})
        if not text:
            return make_response(False, error="缺少 text 或 action")
        if device == "robot":
            hw.send_text_to_robot(text)
        elif device == "glasses":
            hw.send_to_glasses(text)
        else:
            return make_response(False, error="device 必须是 robot 或 glasses")
        return make_response(True, {"ok": True})
    except Exception as e:
        return make_response(False, error=f"发送失败: {e}")


# ---- TGOS 开发者框架（tgos-sdk） ----

def _tgos_sdk_dir():
    """定位随 TG HELPER 分发的 tgos-sdk 目录（源码运行 / PyInstaller 打包 / 发布目录）。"""
    cands = []
    env_dir = os.environ.get("TGOS_SDK_DIR", "").strip()
    if env_dir:
        cands.append(env_dir)
    if getattr(sys, "frozen", False):
        exe_dir = os.path.dirname(os.path.abspath(sys.executable))
        cands.append(os.path.join(exe_dir, "tgos-sdk"))
        meipass = getattr(sys, "_MEIPASS", "")
        if meipass:
            cands.append(os.path.join(meipass, "tgos-sdk"))
    here = os.path.dirname(os.path.abspath(__file__))
    cands.append(os.path.join(os.path.dirname(here), "tgos-sdk"))
    cands.append(os.path.join(here, "tgos-sdk"))
    for c in cands:
        if c and os.path.isdir(c):
            return os.path.abspath(c)
    return ""


def _tgos_sdk_meta():
    sdk_dir = _tgos_sdk_dir()
    meta = {
        "path": sdk_dir,
        "exists": bool(sdk_dir),
        "version": "",
        "boards": [],
        "docs": [],
        "framework_files": 0,
        "mpy_cross": False,
        "upstream": "",
    }
    if not sdk_dir:
        return meta
    try:
        with open(os.path.join(sdk_dir, "VERSION"), "r", encoding="utf-8") as f:
            meta["version"] = f.read().strip()
    except Exception:
        pass
    try:
        with open(os.path.join(sdk_dir, "UPSTREAM.txt"), "r", encoding="utf-8") as f:
            meta["upstream"] = " / ".join([ln.strip() for ln in f.read().splitlines() if ln.strip()][:2])
    except Exception:
        pass
    fw = os.path.join(sdk_dir, "framework")
    try:
        with open(os.path.join(fw, "MANIFEST.txt"), "r", encoding="utf-8") as f:
            meta["framework_files"] = len([ln for ln in f.read().splitlines()
                                           if ln.strip() and not ln.startswith("#")])
    except Exception:
        pass
    boards_dir = os.path.join(fw, "ports", "esp32", "boards")
    if os.path.isdir(boards_dir):
        meta["boards"] = sorted([d for d in os.listdir(boards_dir)
                                 if os.path.isdir(os.path.join(boards_dir, d))])
    docs_dir = os.path.join(sdk_dir, "docs")
    if os.path.isdir(docs_dir):
        meta["docs"] = ["docs/" + fn for fn in sorted(os.listdir(docs_dir))
                        if fn.lower().endswith(".md")]
    meta["mpy_cross"] = os.path.isfile(os.path.join(sdk_dir, "tools", "prebuilt", "mpy-cross.exe"))
    return meta


@app.route("/api/web/tgos_sdk", methods=["GET"])
def web_tgos_sdk():
    """TGOS 开发者框架（tgos-sdk）状态：路径、版本、板级、文档。"""
    try:
        return make_response(True, _tgos_sdk_meta())
    except Exception as e:
        return make_response(False, error=f"读取 TGOS SDK 失败: {e}")


@app.route("/api/web/tgos_sdk/open", methods=["POST"])
def web_tgos_sdk_open():
    """用资源管理器打开 tgos-sdk 目录。"""
    sdk_dir = _tgos_sdk_dir()
    if not sdk_dir:
        return make_response(False, error="未找到 tgos-sdk 目录（请确认它与 TG HELPER 一同分发，或设置环境变量 TGOS_SDK_DIR）")
    try:
        os.startfile(sdk_dir)
        return make_response(True, {"opened": sdk_dir})
    except Exception as e:
        return make_response(False, error=f"打开目录失败: {e}")


@app.route("/api/web/tgos_sdk/open_doc", methods=["POST"])
def web_tgos_sdk_open_doc():
    """用系统默认程序打开 SDK 文档（白名单，仅 SDK 目录内）。"""
    data = request.get_json(silent=True) or {}
    doc = str(data.get("doc", "README.md")).strip()
    allowed = {
        "README.md",
        "docs/ARCHITECTURE.md",
        "docs/PORTING.md",
        "docs/BUILD.md",
        "docs/APP_DEVELOPMENT.md",
        "framework/TGOS_APP_DESIGN.md",
    }
    if doc not in allowed:
        return make_response(False, error="不支持的文档路径")
    sdk_dir = _tgos_sdk_dir()
    if not sdk_dir:
        return make_response(False, error="未找到 tgos-sdk 目录")
    p = os.path.join(sdk_dir, doc.replace("/", os.sep))
    if not os.path.isfile(p):
        return make_response(False, error=f"文档不存在: {doc}")
    try:
        os.startfile(p)
        return make_response(True, {"opened": p})
    except Exception as e:
        return make_response(False, error=f"打开文档失败: {e}")


# ==================== 聊天图片显示机制 ====================

import uuid as _uuid

_IMG_TOKEN_MAP = {}          # token -> {"path": abs, "caption": str}
_IMG_TOKEN_LOCK = threading.Lock()
IMG_CACHE_DIR = os.path.join("screenshots", "cache")

_IMG_EXT_RE = re.compile(r'([^\s"\']+\.(?:png|jpe?g|gif|bmp|webp))', re.IGNORECASE)

# 直接产出图片的工具（执行后自动把图片推送到聊天框）
IMAGE_AUTO_TOOLS = {
    "screenshot": "截图",
    "browser_screenshot": "浏览器截图",
    "browser_screenshot_full_page": "浏览器全页截图",
    "app_screenshot": "截图",
    "generate_image": "AI生成图片",
    "edit_image": "图片编辑",
    "browser_download_images": "下载的图片",
    "show_image": "AI展示图片",
}

# 浏览器操作工具（执行后自动截屏推送到聊天框）
BROWSER_AUTO_SHOT_TOOLS = ("browser_click", "browser_type", "browser_navigate", "browser_navigate_smart",
                           "browser_select_option", "browser_press_key", "browser_hover")


def _register_image(path, caption):
    """注册图片，返回访问 token（文件不存在返回 None）"""
    try:
        path = os.path.abspath(path)
        if not os.path.isfile(path):
            return None
        token = _uuid.uuid4().hex[:16]
        with _IMG_TOKEN_LOCK:
            _IMG_TOKEN_MAP[token] = {"path": path, "caption": caption}
        return token
    except Exception:
        return None


# 工具返回文本中的路径标记词（覆盖含空格路径，如 D:\TG HELPER\...\x.png）
_MARKER_PATTERNS = [
    re.compile(r'saved to\s+(.+)$', re.IGNORECASE),                                              # screenshot
    re.compile(r'(?:截图已保存到|图片已保存到|已保存到|保存到)\s*(.+)$', re.IGNORECASE),         # browser_screenshot / edit_image 等
    re.compile(r'(?:图片不存在[：:]|图片[：:]|保存路径[：:]|输出路径[：:]|文件路径[：:]|输出[：:])\s*(.+)$', re.IGNORECASE),  # show_image
    re.compile(r'已下载\s*\d+\s*张图片到\s*([^\s:]+)(?::\s*(.+))?$', re.IGNORECASE),             # browser_download_images
]


def _push_path_candidates(candidates, chunk):
    """把一段文本切分为多个候选路径（分号/逗号分隔，去除引号与尾部标点）"""
    if not chunk:
        return
    chunk = chunk.strip().strip('"\'')
    for part in re.split(r'[;；]', chunk):
        part = part.strip().strip('"\' ').rstrip('。.，,')
        if not part:
            continue
        # 过滤明显不是路径的片段（无扩展名、无路径分隔符、非绝对路径、非 ./ 开头）
        if (_IMG_EXT_RE.search(part) or "\\" in part or "/" in part
                or os.path.isabs(part) or part.startswith(".")):
            candidates.append(part)


def _extract_image_paths(text):
    """从工具返回文本中提取存在的图片路径列表（兼容路径含空格，去重保序）"""
    if not text:
        return []
    candidates = []
    for raw_line in str(text).splitlines():
        line = raw_line.strip()
        if not line:
            continue
        hit = False
        # 1) 标记词提取：取标记后到行尾的完整路径（允许空格）
        for pat in _MARKER_PATTERNS:
            m = pat.search(line)
            if not m:
                continue
            hit = True
            groups = m.groups()
            if len(groups) == 1:
                _push_path_candidates(candidates, groups[0])
            else:
                # browser_download_images: output_dir + 分号分隔的图片文件名
                out_dir, files = groups[0], (groups[1] or "")
                if out_dir:
                    for part in re.split(r'[;；]', files):
                        part = part.strip().strip('"\'')
                        if part:
                            candidates.append(os.path.join(out_dir, part))
            break
        if hit:
            continue
        # 2) 独立路径行（generate_image 的 "- path" 格式）
        m = re.match(r'^[-*•]\s*(.+)$', line)
        if m:
            _push_path_candidates(candidates, m.group(1))
            continue
        # 3) fallback：行内含图片扩展名，从最后一个扩展名起点向行首回溯到分隔符
        last = None
        for m in _IMG_EXT_RE.finditer(line):
            last = m
        if last:
            start = last.start()
            while start > 0 and line[start - 1] not in ' \t"\'，,;；':
                start -= 1
            _push_path_candidates(candidates, line[start:])
    # 校验存在性 + 去重保序
    paths = []
    for p in candidates:
        if not os.path.isabs(p):
            p = os.path.abspath(p)
        if os.path.isfile(p):
            paths.append(p)
    seen, out = set(), []
    for p in paths:
        if p not in seen:
            seen.add(p)
            out.append(p)
    return out


def _clean_img_cache():
    """清空浏览器截屏缓存目录（程序启动/退出时调用）"""
    try:
        if os.path.isdir(IMG_CACHE_DIR):
            for f in os.listdir(IMG_CACHE_DIR):
                try:
                    os.remove(os.path.join(IMG_CACHE_DIR, f))
                except Exception:
                    pass
    except Exception:
        pass


def _wrap_tools_for_images(chat_tools, q):
    """包装 Tools 实例：产生图片的工具自动推送 image 事件；浏览器操作后自动截屏"""
    from types import MethodType
    orig_browser_shot = getattr(chat_tools, "browser_screenshot", None)
    orig_browser_shot_fn = orig_browser_shot.__func__ if orig_browser_shot else None

    def wrap(orig_fn, caption):
        """orig_fn 为未绑定函数；wrapper 经 MethodType 绑定实例，self 自动注入"""
        def wrapper(self, *args, **kwargs):
            result = orig_fn(self, *args, **kwargs)
            text = str(result)
            paths = _extract_image_paths(text)
            if paths:
                for p in paths:
                    token = _register_image(p, caption)
                    if token:
                        q.put(("image", {"token": token, "caption": caption, "path": p}))
            elif "图片不存在" in text or ("ERROR" in text and "图片" in text):
                # 展示图片失败（文件不存在）：推送占位符事件（token=None，前端显示占位不可点击）
                arg_path = kwargs.get("path") or (args[0] if args else "") or ""
                q.put(("image", {"token": None, "caption": caption, "path": str(arg_path)}))
            return result
        return wrapper

    for name, caption in IMAGE_AUTO_TOOLS.items():
        if hasattr(chat_tools, name):
            try:
                fn = getattr(chat_tools, name)
                fn = fn.__func__ if hasattr(fn, '__func__') else fn
                setattr(chat_tools, name, MethodType(wrap(fn, caption), chat_tools))
            except Exception:
                pass

    def wrap_shot(orig_fn):
        def wrapper(self, *args, **kwargs):
            result = orig_fn(self, *args, **kwargs)
            try:
                os.makedirs(IMG_CACHE_DIR, exist_ok=True)
                shot_path = os.path.join(IMG_CACHE_DIR, "browser_%s.png" % datetime.now().strftime("%H%M%S_%f")[:14])
                if orig_browser_shot_fn:
                    sr = orig_browser_shot_fn(self, path=shot_path)
                else:
                    sr = chat_tools.browser_screenshot(path=shot_path)
                for p in _extract_image_paths(sr):
                    token = _register_image(p, "浏览器操作截图")
                    if token:
                        q.put(("image", {"token": token, "caption": "浏览器操作截图", "path": p}))
            except Exception:
                pass
            return result
        return wrapper

    for name in BROWSER_AUTO_SHOT_TOOLS:
        if hasattr(chat_tools, name):
            try:
                fn = getattr(chat_tools, name)
                fn = fn.__func__ if hasattr(fn, '__func__') else fn
                setattr(chat_tools, name, MethodType(wrap_shot(fn), chat_tools))
            except Exception:
                pass


@app.route("/api/web/image/<token>")
def web_image(token):
    """按 token 返回图片文件"""
    with _IMG_TOKEN_LOCK:
        info = _IMG_TOKEN_MAP.get(token)
    if not info:
        return "Not Found", 404
    try:
        return send_file(info["path"])
    except Exception:
        return "Not Found", 404


@app.route("/api/web/open_file", methods=["POST"])
def web_open_file():
    """在文件管理器中定位/打开文件: {"path": "绝对路径"}"""
    data = request.get_json() or {}
    path = str(data.get("path", "")).strip()
    if not path or not os.path.isfile(path):
        return make_response(False, error="文件不存在")
    try:
        os.startfile(path)
        return make_response(True, {"opened": path})
    except Exception as e:
        return make_response(False, error=f"打开失败: {e}")


@app.route("/api/web/ask/answer", methods=["POST"])
def web_ask_answer():
    """用户回答 ask_user 提问: {"id": "...", "answers": [...], "text": "...", "extra": "..."}"""
    data = request.get_json() or {}
    qid = str(data.get("id", "")).strip()
    if not qid:
        return make_response(False, error="缺少提问 id")
    with _ask_registry["lock"]:
        item = _ask_registry["pending"].get(qid)
    if not item:
        return make_response(False, error="提问不存在或已过期")
    item["answer"]["answer"] = {
        "answers": data.get("answers") or [],
        "text": str(data.get("text") or "").strip(),
        "extra": str(data.get("extra") or "").strip(),
    }
    item["event"].set()
    return make_response(True, {"answered": True})


@app.route("/api/web/confirm/answer", methods=["POST"])
def web_confirm_answer():
    """危险操作确认结果: {"token": "...", "approved": true|false}"""
    data = request.get_json() or {}
    token = str(data.get("token", "")).strip()
    approved = bool(data.get("approved", False))
    if not token:
        return make_response(False, error="缺少确认 token")
    with _confirm_registry["lock"]:
        item = _confirm_registry["pending"].get(token)
    if not item:
        return make_response(False, error="确认请求不存在或已过期")
    item["approved"] = approved
    item["event"].set()
    return make_response(True, {"approved": approved})


# ==================== 首启引导（依赖检查/安装/硬件检测/配置向导/部署） ====================

@app.route("/api/web/setup/status")
def web_setup_status():
    """首启状态：是否已配置 + 缺失依赖列表"""
    from config_manager import is_configured
    missing = _get_missing_deps()
    return make_response(True, {
        "configured": is_configured(),
        "missing_deps": missing,
        "missing_count": len(missing),
        "all_deps_ok": len(missing) == 0,
    })


@app.route("/api/web/setup/hardware")
def web_setup_hardware():
    """硬件检测 + 推荐模型列表"""
    try:
        from hardware_detector import HardwareDetector
        grade = HardwareDetector.get_grade()
        hardware = {
            "cpu": HardwareDetector.get_cpu_info(),
            "memory": HardwareDetector.get_memory_gb(),
            "gpu": HardwareDetector.get_gpu_info(),
            "grade": grade,
        }
    except Exception as e:
        return make_response(False, error=f"硬件检测失败: {e}")
    recs = []
    try:
        rec_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "model_recommendations.json")
        with open(rec_path, "r", encoding="utf-8") as f:
            data = json.load(f)
        recs = data.get(grade, []) or []
    except Exception:
        recs = []
    return make_response(True, {"hardware": hardware, "models": recs})


@app.route("/api/web/setup/config", methods=["POST"])
def web_setup_config():
    """保存引导配置: {"config": {...}}"""
    from config_manager import update_config, is_configured
    data = request.get_json() or {}
    cfg = data.get("config")
    if not isinstance(cfg, dict):
        return make_response(False, error="config 必须是对象")
    update_config(cfg)
    return make_response(True, {"saved": True, "configured": is_configured()})


@app.route("/api/web/setup/install", methods=["POST"])
def web_setup_install():
    """后台安装缺失依赖: {"packages": [...] 可选，默认全部缺失}"""
    data = request.get_json() or {}
    requested = data.get("packages")
    missing = _get_missing_deps()
    if isinstance(requested, list):
        missing = [p for p in missing if p in requested]
    if not missing:
        return make_response(True, {"started": False, "message": "没有缺失的依赖"})
    task_id = _new_setup_task("install")
    with _SETUP_TASKS_LOCK:
        _SETUP_TASKS[task_id]["extra"] = {"total": len(missing), "packages": missing}

    def run():
        logs = _SETUP_TASKS[task_id]["logs"]
        installed_pkgs, failed = [], []
        for i, pkg in enumerate(missing):
            logs.append(f"[{i+1}/{len(missing)}] 安装 {pkg} ...")
            if _pip_install_multi(pkg, logs.append):
                installed_pkgs.append(pkg)
                logs.append(f"✅ {pkg} 完成")
            else:
                failed.append(pkg)
                logs.append(f"❌ {pkg} 安装失败（可稍后重试）")
        with _SETUP_TASKS_LOCK:
            t = _SETUP_TASKS[task_id]
            t["done"] = True
            t["success"] = not failed
            t["extra"].update({"installed": installed_pkgs, "failed": failed})

    threading.Thread(target=run, daemon=True).start()
    return make_response(True, {"started": True, "task_id": task_id})


@app.route("/api/web/setup/task")
def web_setup_task():
    """查询后台任务状态（安装/部署）: ?id=xxx"""
    task_id = request.args.get("id", "")
    with _SETUP_TASKS_LOCK:
        t = _SETUP_TASKS.get(task_id)
    if not t:
        return make_response(False, error="任务不存在")
    return make_response(True, {
        "type": t["type"],
        "done": t["done"],
        "success": t["success"],
        "logs": list(t["logs"]),
        "extra": t.get("extra") or {},
    })


@app.route("/api/web/setup/deploy", methods=["POST"])
def web_setup_deploy():
    """后台部署本地模型: {"model": "模型名"}"""
    data = request.get_json() or {}
    model = str(data.get("model") or "").strip()
    if not model:
        return make_response(False, error="缺少 model 参数")
    task_id = _new_setup_task("deploy")
    with _SETUP_TASKS_LOCK:
        _SETUP_TASKS[task_id]["extra"] = {"model": model}

    def run():
        logs = _SETUP_TASKS[task_id]["logs"]
        logs.append(f"开始部署本地模型: {model}（首次需下载，请耐心等待）...")
        try:
            from local_model_manager import LocalModelManager
            manager = LocalModelManager()
            result = {}

            def cb(success, res):
                result["success"] = bool(success)
                result["result"] = str(res)
                with _SETUP_TASKS_LOCK:
                    t = _SETUP_TASKS[task_id]
                    t["done"] = True
                    t["success"] = bool(success)
                    t["extra"].update({"result": str(res)})
                logs.append("✅ 部署成功" if success else f"❌ 部署失败: {res}")

            manager.deploy_model(model, callback=cb)
            # 若 callback 未触发（同步返回），兜底标记完成
            if not result:
                with _SETUP_TASKS_LOCK:
                    t = _SETUP_TASKS[task_id]
                    t["done"] = True
                    t["success"] = False
                    t["extra"].update({"result": "部署进程未返回结果"})
        except Exception as e:
            with _SETUP_TASKS_LOCK:
                t = _SETUP_TASKS[task_id]
                t["done"] = True
                t["success"] = False
                t["extra"].update({"result": str(e)})
            logs.append(f"❌ 部署异常: {e}")

    threading.Thread(target=run, daemon=True).start()
    return make_response(True, {"started": True, "task_id": task_id})


# ==================== 聊天（SSE 流式） ====================

@app.route("/api/web/chat/stream", methods=["POST"])
def web_chat_stream():
    """SSE 流式聊天。请求体: {"prompt": "...", "persona": "TGAI"}
    事件: data: {"type":"msg"|"sys"|"image"|"done"|"error", "text":"..."}
    人格以磁盘 config 为唯一真相源（前端切换人格会写 config），避免人设/记忆串人格。"""
    data = request.get_json() or {}
    prompt = str(data.get("prompt", "")).strip()
    fun_mode = bool(data.get("fun_mode", False))
    # 唯一真相源：config 当前人格（前端 state 可能滞后于外部改动）
    persona = getattr(config, "current_personality", "TGAI") or "TGAI"
    if not prompt:
        return make_response(False, error="缺少 prompt")
    if not _chat_lock.acquire(blocking=False):
        return make_response(False, error="AI 正在处理其他消息，请稍后再试")

    def gen():
        try:
            yield from _chat_stream_impl(prompt, persona, fun_mode)
        finally:
            _chat_lock.release()

    return Response(
        stream_with_context(gen()),
        mimetype="text/event-stream",
        headers={
            "Cache-Control": "no-cache",
            "X-Accel-Buffering": "no",
            "Connection": "keep-alive",
        },
    )


class _MultiAgentGui:
    """多Agent调度器需要的最小 GUI 适配（Web 端无桌面确认框）。"""

    def request_confirmation(self, message):
        # 多 Agent 没有交互确认通道，待确认危险操作直接拒绝
        print(f"[多Agent] 已拦截待确认操作: {message}")
        return False


def _configure_multi_agent():
    """按配置创建/重建多 Agent 调度器，返回 (ok, error)。"""
    global _MULTI_AGENT
    with _MULTI_AGENT_LOCK:
        enabled = bool(getattr(config, "multi_agent_enabled", False))
        if not enabled:
            if _MULTI_AGENT is not None:
                try:
                    _MULTI_AGENT.stop()
                except Exception:
                    pass
                _MULTI_AGENT = None
            return True, None
        planner = getattr(config, "multi_agent_planner_persona", "TGAI")
        worker = getattr(config, "multi_agent_worker_persona", "艾依")
        reviewer = getattr(config, "multi_agent_reviewer_persona", "塔戈")
        if len({planner, worker, reviewer}) < 3:
            return False, "三个 Agent 的人格必须各不相同"
        try:
            from multi_agent_v2 import MultiAgentOrchestrator
            if _MULTI_AGENT is not None:
                try:
                    _MULTI_AGENT.stop()
                except Exception:
                    pass
            orch = MultiAgentOrchestrator(_MultiAgentGui())
            orch.configure(True, planner, worker, reviewer)
            _MULTI_AGENT = orch
            return True, None
        except Exception as e:
            _MULTI_AGENT = None
            return False, f"初始化多Agent失败: {e}"


def _multi_agent_stream_impl(prompt, stop_evt):
    """把多Agent工作流事件转换成与普通聊天相同的 SSE 事件。"""
    orch = _MULTI_AGENT
    if orch is None:
        return
    q = queue.Queue()

    def sse(kind, payload):
        return "data: " + json.dumps({"type": kind, "text": payload}, ensure_ascii=False) + "\n\n"

    def on_agent_message(persona, msg, role):
        q.put(("msg", f"【{persona}】{msg}"))

    def on_tasks():
        q.put(("todo", {"list": [
            {"content": f"{t.index}. {t.description}", "status": t.status}
            for t in list(orch.task_list)
        ]}))

    orch.on_agent_message = on_agent_message
    orch.on_task_list_updated = on_tasks
    orch.task_list = []
    try:
        orch.start(prompt)
        while orch.is_running or not q.empty():
            if stop_evt.is_set():
                orch.stop()
            try:
                kind, payload = q.get(timeout=0.3)
            except queue.Empty:
                continue
            yield sse(kind, payload)
    except Exception as e:
        yield sse("sys", f"多Agent执行异常: {e}")
    finally:
        try:
            orch.stop()
        except Exception:
            pass
    yield sse("done", {"persona": getattr(config, "current_personality", "TGAI")})


def _fun_mode_stream_impl(prompt, stop_evt):
    """热闹模式：多个人格轮流发言，最多 3 轮，直到有人写 <END_DISCUSSION>。"""
    import time as _time

    def sse(kind, payload):
        return "data: " + json.dumps({"type": kind, "text": payload}, ensure_ascii=False) + "\n\n"

    personas = [p for p in _scan_personas() if p.get("name")]
    if len(personas) < 2:
        yield sse("sys", "热闹模式至少需要两个 AI 人格")
        return
    yield sse("sys", "🔥 热闹模式开始：" + "、".join(p["name"] for p in personas))
    ended = False
    for rnd in range(1, 4):
        for p in personas:
            if stop_evt.is_set():
                return
            name = p["name"]
            persona_prompt = p.get("prompt") or ""
            out = []
            mem = None
            try:
                from agent import AIAgent
                from config import AgentConfig
                from memory import Memory
                from skill_manager import SkillManager
                from tools import Tools

                cfg = AgentConfig()
                mem = Memory(cfg.memory_dir, persona_name=name)
                tls = Tools(mem, confirm_callback=lambda _m: False,
                            output_callback=lambda _s: None,
                            task_scheduler=None, gui=None)
                ag = AIAgent(cfg, mem, tls,
                             skill_manager=SkillManager(getattr(cfg, "skills_dirs", ["./skills"])))
                ag.output_callback = lambda s: out.append(str(s))
                ag.system_output_callback = lambda _s: None
                ag.stop_event = stop_evt
                ag.set_personality(name, persona_prompt)
                others = "、".join(x["name"] for x in personas if x["name"] != name)
                instruction = (
                    f"现在是热闹模式，你以角色【{name}】的身份发言。\n"
                    f"你将和{others}一起讨论并完成任务，各自保持独立性格，不要替别人说话。\n"
                    f"这是第 {rnd} 轮。若讨论已经充分，请在最后一行单独写 <END_DISCUSSION>。"
                )
                ag.run(f"{instruction}\n\n用户原始消息：{prompt}")
            except Exception as e:
                yield sse("sys", f"【{name}】发言失败: {e}")
            finally:
                if mem is not None:
                    try:
                        mem.shutdown()
                    except Exception:
                        pass
            text = (out[-1] if out else "").strip()
            if not text:
                continue
            ended = "<END_DISCUSSION>" in text
            text = text.replace("<END_DISCUSSION>", "").strip()
            yield sse("msg", f"【{name}】{text}")
            if ended:
                break
            _time.sleep(0.2)
        if ended:
            break
    yield sse("done", {"persona": getattr(config, "current_personality", "TGAI")})


def _os_getuser():
    try:
        import getpass
        return getpass.getuser() or "本机用户"
    except Exception:
        return "本机用户"


def _chat_stream_impl(prompt, persona, fun_mode=False):
    """在生成器内运行 Agent 任务，把输出逐个推送为 SSE 事件"""
    global _chat_stop_event
    if fun_mode:
        stop_evt = threading.Event()
        _chat_stop_event = stop_evt
        yield from _fun_mode_stream_impl(prompt, stop_evt)
        return
    if _MULTI_AGENT is not None:
        stop_evt = threading.Event()
        _chat_stop_event = stop_evt
        yield from _multi_agent_stream_impl(prompt, stop_evt)
        return
    from agent import AIAgent
    from config import AgentConfig
    from memory import Memory
    from skill_manager import SkillManager
    from tools import Tools

    fresh = AgentConfig()
    # 保证人设提示词与记忆使用同一个人格（跟随前端请求的人格，避免与磁盘 config 不同步）
    fresh.current_personality = persona
    mem = Memory(fresh.memory_dir, persona_name=persona)
    q = queue.Queue()
    stop_evt = threading.Event()
    _chat_stop_event = stop_evt

    def ocb(msg):
        q.put(("msg", str(msg)))

    def scb(msg):
        text = str(msg)
        # agent 推送的任务清单 [TODO]{json}[/TODO] → 转成 todo 事件（前端渲染任务卡片）
        tm = re.search(r'\[TODO\]([\s\S]*?)\[/TODO\]', text)
        if tm:
            try:
                q.put(("todo", json.loads(tm.group(1))))
            except Exception:
                q.put(("sys", text))
        else:
            q.put(("sys", text))

    chat_tools = Tools(mem,
                       confirm_callback=lambda m: _ask_web_confirmation(q, m, stop_evt),
                       output_callback=ocb,
                       task_scheduler=None,
                       gui=None)
    # 注入子Agent（兵）输出回调：子Agent 运行事件推送到 SSE，前端以嵌套卡片展示
    def sub_cb(kind, payload):
        payload = dict(payload or {})
        payload["kind"] = kind
        q.put(("sub", payload))
    chat_tools.subagent_callback = sub_cb
    chat_tools.subagent_depth = 0
    chat_tools.subagent_id = None
    chat_tools.subagent_stop_event = stop_evt
    # 注入提问（ask_user）支持：推送到 SSE，前端渲染单选/多选表单，用户确认后经 API 回填
    chat_tools.ask_registry = _ask_registry
    chat_tools.ask_push = lambda payload: q.put(("ask", payload))
    # 包装工具：产生图片自动推送 image 事件
    _wrap_tools_for_images(chat_tools, q)
    skill_manager = SkillManager(getattr(fresh, "skills_dirs", ["./skills"]))
    agent = AIAgent(fresh, mem, chat_tools, skill_manager=skill_manager)
    agent.output_callback = ocb
    agent.system_output_callback = scb
    agent.stop_event = stop_evt
    agent.input_source = "本地聊天框（%s）" % _os_getuser()
    agent.output_target = "本地聊天框"

    def sse(kind, text):
        return "data: " + json.dumps({"type": kind, "text": text}, ensure_ascii=False) + "\n\n"

    t = threading.Thread(target=agent.run, args=(prompt,), daemon=True)
    t.start()
    try:
        while t.is_alive() or not q.empty():
            try:
                kind, msg = q.get(timeout=0.3)
            except queue.Empty:
                continue
            # image 事件：msg 是 dict（token/caption/path），直接作为 text 推送
            yield sse(kind, msg)
    finally:
        try:
            mem.shutdown()
        except Exception:
            pass
    # done 事件携带实际使用的人格，供前端同步 UI
    yield sse("done", {"persona": persona})


# ==================== 台灯/眼镜消息：走和输入框发送完全相同的聊天线路 ====================
def _web_chat_device_executor(task_id, task, persona, auto_confirm, max_iterations):
    """GUI/Web 进程内执行器：把台灯/眼镜委托当作「用户在输入框发的一条消息」。

    - 用户气泡：api_server 提交任务时已发 device_user 事件（原文 + 设备名）
    - 思考/工具/流式回答：复用 _chat_stream_impl（与 /api/web/chat/stream 完全相同），
      把每个 SSE 事件经 /api/web/events 下发（device_chat），前端用输入框那套 streamApply 渲染
    - 回答写回 AgentTaskRunner（眼镜 say / 台灯轮询 PC 回复都靠它）
    """
    import api_server as _as
    src_label = _as._device_source_from_task(task)
    try:
        _as.mark_webchat_task(task_id, True)
    except Exception:
        pass

    def emit(payload):
        if src_label:
            try:
                _publish_bot_event("device_chat", json.dumps(payload, ensure_ascii=False), src_label)
            except Exception:
                pass

    def emit_error_and_done(msg_text):
        emit({"type": "error", "text": str(msg_text)[:400]})
        emit({"type": "done", "text": {"persona": persona or getattr(config, "current_personality", "TGAI")}})

    got_lock = False
    got_done = False
    try:
        got_lock = _chat_lock.acquire(timeout=120)
        if not got_lock:
            emit_error_and_done("电脑正在处理其他消息，请稍后再试")
            _as.AgentTaskRunner._mark_error(task_id, "电脑正在处理其他消息，请稍后再试")
            return
        effective_persona = getattr(config, "current_personality", persona or "TGAI") or "TGAI"
        final = ""
        err = ""
        for chunk in _chat_stream_impl(task, effective_persona, False):
            s = str(chunk).strip()
            if not s.startswith("data: "):
                continue
            try:
                ev = json.loads(s[6:])
            except Exception:
                continue
            if ev.get("type") == "msg":
                t = ev.get("text")
                if isinstance(t, str) and t.strip():
                    final = t
            elif ev.get("type") == "error":
                err = str(ev.get("text") or "错误")
            if ev.get("type") == "done":
                got_done = True
            emit(ev)
        if not got_done:
            emit({"type": "done", "text": {"persona": effective_persona}})
            got_done = True
        if err and not final:
            _as.AgentTaskRunner._mark_error(task_id, err)
        else:
            _as.AgentTaskRunner._mark_done(task_id, final)
    except Exception as e:
        try:
            if not got_done:
                emit_error_and_done(e)
                got_done = True
        except Exception:
            pass
        try:
            _as.AgentTaskRunner._mark_error(task_id, str(e)[:400])
        except Exception:
            pass
    finally:
        if got_lock:
            try:
                _chat_lock.release()
            except Exception:
                pass


try:
    import api_server as _as_exec
    _as_exec.AgentTaskRunner.set_executor(_web_chat_device_executor)
except Exception as _exec_err:
    print("[TG HELPER Web] 设备消息聊天执行器注册失败:", _exec_err)


@app.route("/api/web/events")
def web_events():
    """Web UI 外部消息事件流（QQ/微信消息实时同步到聊天区）。"""
    q = queue.Queue()
    try:
        last_id = int(request.headers.get("Last-Event-ID") or 0)
    except Exception:
        last_id = 0
    if last_id > _BOT_EVENT_SEQ:
        last_id = 0
    with _BOT_EVENT_LOCK:
        _BOT_SUBSCRIBERS.add(q)
        history = list(_BOT_EVENTS)
    if last_id:
        history = [ev for ev in history if ev.get("id", 0) > last_id]
    else:
        history = history[-50:]

    def gen():
        try:
            yield "retry: 3000\n\n"
            for ev in history:
                yield f"id: {ev['id']}\ndata: {json.dumps(ev, ensure_ascii=False)}\n\n"
            while True:
                try:
                    ev = q.get(timeout=15)
                except queue.Empty:
                    yield ": ping\n\n"
                    continue
                yield f"id: {ev['id']}\ndata: {json.dumps(ev, ensure_ascii=False)}\n\n"
        finally:
            with _BOT_EVENT_LOCK:
                _BOT_SUBSCRIBERS.discard(q)

    return Response(stream_with_context(gen()), mimetype="text/event-stream",
                    headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no",
                             "Connection": "keep-alive"})


@app.route("/api/web/chat/stop", methods=["POST"])
def web_chat_stop():
    """停止当前正在进行的聊天"""
    _chat_stop_event.set()
    return make_response(True, {"stopped": True})


# ==================== Web 静态页面 ====================

@app.route("/favicon.ico")
def favicon():
    """浏览器标签页图标；没有 ico 时返回 204，避免日志 405。"""
    ico = os.path.join(os.path.dirname(os.path.abspath(__file__)), "icon", "TGAI.ico")
    if os.path.isfile(ico):
        return send_file(ico, mimetype="image/x-icon")
    return "", 204


@app.route("/")
def web_root():
    """根路径直接跳转到 Web 界面，避免浏览器打开 127.0.0.1:5002 时 405。"""
    return redirect("/web/index.html")


@app.route("/web/")
@app.route("/web/<path:filename>")
def web_static(filename="index.html"):
    """服务 web_ui/ 目录下的静态页面"""
    safe = os.path.normpath(filename)
    if safe.startswith("..") or os.path.isabs(safe):
        return "Not Found", 404
    fp = os.path.join(WEB_UI_DIR, safe)
    if not os.path.isfile(fp):
        return "Not Found", 404
    return send_file(fp)


@app.route("/api/web/user/avatar")
def web_user_avatar():
    """返回当前 Windows 系统账户头像（找不到则 404，前端回退默认图标）"""
    try:
        import winreg
        import subprocess as _sp
        out = _sp.run(["whoami", "/user"], capture_output=True, text=True, timeout=10).stdout
        m = re.search(r"S-\d+(-\d+)+", out)
        if not m:
            return "Not Found", 404
        key = winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE,
            r"SOFTWARE\Microsoft\Windows\CurrentVersion\AccountPicture\Users\\" + m.group(0)
        )
        # 优先高分辨率版本
        for name in ("Image640", "Image448", "Image192", "Image96", "Image64", "Image40", "Image32"):
            try:
                path = winreg.QueryValueEx(key, name)[0]
                if isinstance(path, str) and os.path.isfile(path):
                    return send_file(path)
            except OSError:
                continue
    except Exception:
        pass
    return "Not Found", 404


# ==================== 独立运行入口 ====================

def run(host="127.0.0.1", port=5002):
    """启动服务（线程方式），返回 (host, port, server)"""
    _clean_img_cache()  # 清理上次遗留的浏览器截屏缓存
    # 与旧 PyQt 版一致：开启“自动备份并清空短期记忆”时，启动时执行一次
    try:
        if getattr(config, "auto_backup_short_term", False):
            from memory import Memory
            _m = Memory(config.memory_dir, persona_name=getattr(config, "current_personality", "TGAI"))
            _bak = _m.backup_short_term()
            if _bak:
                print(f"[记忆] 已备份短期记忆到 {_bak}")
                _m.clear_short_term()
            _m.shutdown()
    except Exception as e:
        print(f"[记忆] 自动备份失败: {e}")
    from werkzeug.serving import make_server
    srv = make_server(host, port, app, threaded=True)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    # 恢复旧 PyQt 版“启动时按配置自动启动 QQ 机器人”的行为
    try:
        _ensure_qq_bot_running()
    except Exception as e:
        print(f"[QQ机器人] 自启动检查失败: {e}")
    try:
        _ensure_wechat_running()
    except Exception as e:
        print(f"[微信机器人] 自启动检查失败: {e}")
    try:
        _get_task_sched()
    except Exception as e:
        print(f"[定时任务] 自启动失败: {e}")
    try:
        if getattr(config, "inspector_enabled", False):
            _ins = _get_inspector()
            _ins.set_interval(int(getattr(config, "inspector_interval", 3600) or 3600))
            _ins.set_startup_delay(int(getattr(config, "inspector_startup_delay", 600) or 0))
            _ins.start()
    except Exception as e:
        print(f"[巡检] 自启动失败: {e}")
    try:
        _ok, _err = _configure_multi_agent()
        if not _ok:
            print(f"[多Agent] {_err}")
    except Exception as e:
        print(f"[多Agent] 自启动失败: {e}")
    return host, port, srv


def start_bridge_inprocess():
    """Bring the 5001 bridge up when the application starts.

    The UI asks /api/web/bridge/status and treats a stopped bridge as "not connected", so leaving the bridge to a
    manual click meant a fresh double-click start looked broken: the window was up, the server was up, and every
    control waited on a service nobody had started. Starting it here matches what the wearer expects from a launcher.
    """
    global _web_bridge_server
    if _web_bridge_server is not None:
        try:
            _as._udp_discovery_start()
        except Exception as _e:
            print(f"[TG HELPER Web] broadcast discovery failed: {_e}")
        return True
    try:
        import api_server as _as
        from werkzeug.serving import make_server
        _as.API_KEY = getattr(config, "bridge_api_key", "") or ""
        _as.BRIDGE_CODE = getattr(config, "bridge_code", "") or ""
        _web_bridge_server = make_server("0.0.0.0", 5001, _as.app, threaded=True)
        threading.Thread(target=_web_bridge_server.serve_forever, daemon=True).start()
        print("[TG HELPER Web] 桥接服务已自动启动: 0.0.0.0:5001")
        return True
    except Exception as e:
        print(f"[TG HELPER Web] 桥接服务自动启动失败: {e}")
        return False
        try:
            _as._udp_discovery_start()
        except Exception as _e:
            print(f"[TG HELPER Web] 广播发现启动失败: {_e}")




@app.route("/api/web/link_tasks", methods=["GET"])
def web_link_tasks():
    """Tasks the bridge (5001) ran for the glasses or the phone.

    They live in the bridge process, which the chat view here knows nothing about, so the desktop showed no sign of a
    task the wearer had just started from the glasses. This proxy lets the chat render them as normal messages.
    """
    import urllib.request as _u
    key = getattr(config, "bridge_api_key", "") or ""
    req = _u.Request("http://127.0.0.1:5001/api/agent/tasks", headers={"X-API-Key": key})
    try:
        with _u.urlopen(req, timeout=4) as r:
            return app.response_class(r.read(), mimetype="application/json")
    except Exception as exc:
        return make_response(True, {"tasks": [], "unavailable": str(exc)[:80]})


def launch_web_ui(host="127.0.0.1", port=5002):
    """启动完整 Web 界面（服务 + pywebview 窗口）"""
    host, port, srv = run(host, port)
    print(f"[TG HELPER Web] 服务已启动: http://{host}:{port}/web/index.html")
    start_bridge_inprocess()
    try:
        import webview
    except ImportError:
        print("[TG HELPER Web] 未安装 pywebview，请先: pip install pywebview")
        print("或用 --no-gui 模式浏览器访问: http://%s:%d/web/index.html" % (host, port))
        srv.shutdown()
        raise
    # Stamp the URL so the embedded browser cannot serve the previous page from its cache. A stale index loaded
    # against a fresh backend is what made the window show an old shell while the server answered correctly.
    _ui_url = "http://%s:%d/web/index.html?v=%d" % (host, port, int(time.time()))
    print("[TG HELPER Web] 调试已开启：窗口内按 F12 或 Ctrl+Shift+I 打开控制台（右键也可检查元素）")
    webview.create_window(
        "TG HELPER",
        _ui_url,
        width=1440, height=900, min_size=(960, 680),
        background_color="#0f1115", text_select=False,
    )
    webview.start(debug=True)
    srv.shutdown()
    _clean_img_cache()  # 退出时删除浏览器截屏缓存
    print("[TG HELPER Web] 已退出")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="TG HELPER Web API Server")
    parser.add_argument("--port", type=int, default=5002, help="服务端口（默认 5002）")
    parser.add_argument("--host", default="127.0.0.1", help="监听地址（默认 127.0.0.1）")
    parser.add_argument("--no-gui", action="store_true", help="仅启动服务，浏览器手动访问 http://127.0.0.1:PORT/web/")
    args = parser.parse_args()

    if args.no_gui:
        host, port, srv = run(args.host, args.port)
        print(f"[TG HELPER Web] 服务已启动: http://{host}:{port}/web/index.html")
        print("[TG HELPER Web] 浏览器调试模式，Ctrl+C 退出")
        try:
            threading.Event().wait()
        except KeyboardInterrupt:
            pass
        srv.shutdown()
    else:
        launch_web_ui(args.host, args.port)
