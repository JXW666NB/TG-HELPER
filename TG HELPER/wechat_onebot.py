# -*- coding: utf-8 -*-
"""微信机器人 OneBot v11 WebSocket 服务端

架构：微信 → miloto(微信桥) → 本服务端 → TG HELPER AI → 回复微信

本模块实现 OneBot v11 的「正向 WebSocket 服务端」：
  - 监听 chat_wechat_port（默认 19777），接受 miloto 作为 OneBot 客户端连入；
  - 接收 miloto 推送的 message 事件（微信私聊/群聊消息），交给 TG HELPER AI 处理；
  - 把 AI 回复封装成 send_private_msg / send_group_msg API 调用发回 miloto，
    miloto 再转发到微信。

协议对齐 miloto（net/onebot_client.py + onebot_proto.py）：
  - 客户端连上后先发 meta_event(lifecycle/heartbeat)；
  - 客户端推送 message 事件（post_type=message）；
  - 服务端向客户端发 API 调用（action + params），客户端回响应（echo 对应）。

依赖：websockets（已装，与 miloto 同库）。
"""
from __future__ import annotations

import asyncio
import json
import queue
import re
import threading
import time
import uuid

import websockets

# ==================== 全局状态 ====================
_lock = threading.Lock()
_server = None          # websockets.serve 返回的 server 对象
_thread = None          # 事件循环线程
_loop = None            # 事件循环
_ws = None              # 当前已连接的 miloto 客户端
_ws_lock = threading.Lock()
_running = False
_self_id = "miloto"     # 客户端 self_id（连接时从 X-Self-ID 头读取）
_ai_busy = threading.Lock()   # 同一时刻只处理一条微信消息
_event_callback = None        # Web UI 同步回调


def set_event_callback(callback):
    global _event_callback
    _event_callback = callback


def _emit(kind, text):
    cb = _event_callback
    if cb and text:
        try:
            cb(kind, str(text))
        except Exception:
            pass


def is_running() -> bool:
    return _running


def is_connected() -> bool:
    with _ws_lock:
        return _ws is not None


# ==================== 发送给 miloto ====================
def _send_api(action: str, params: dict) -> bool:
    """向 miloto 发送一条 OneBot API 调用，返回是否成功投递。"""
    with _ws_lock:
        ws = _ws
    if ws is None or _loop is None:
        return False
    payload = {
        "action": action,
        "params": params,
        "echo": uuid.uuid4().hex,
    }
    try:
        fut = asyncio.run_coroutine_threadsafe(
            ws.send(json.dumps(payload, ensure_ascii=False)), _loop)
        fut.result(timeout=5)
        return True
    except Exception as e:
        print(f"[微信OneBot] 发送 API 失败: {e}")
        return False


def send_private_msg(user_id, message) -> bool:
    return _send_api("send_private_msg", {"user_id": user_id, "message": message})


def send_group_msg(group_id, message) -> bool:
    return _send_api("send_group_msg", {"group_id": group_id, "message": message})


# ==================== AI 处理 ====================
def _run_agent_collect(prompt: str, persona: str, is_owner: bool = False,
                       destination: str = "", workflow_callback=None):
    """运行 Agent 任务，收集完整输出文本返回。

    复用 web_api_server._chat_stream_impl 的 Agent 构建方式，但把输出收集到
    列表而非 SSE 队列。返回 (final_text, error)。
    非主人使用 GuestTools 白名单，危险/隐私工具在 schema 阶段就不存在。
    """
    from agent import AIAgent
    from config import AgentConfig
    from memory import Memory
    from skill_manager import SkillManager
    from tools import Tools
    from permissions import GuestTools, GUEST_NOTICE, OWNER_NOTICE

    fresh = AgentConfig()
    fresh.current_personality = persona
    # 所有渠道（本地/QQ/微信、主人/访客、群聊/私聊）共用同一份人格记忆
    mem = Memory(fresh.memory_dir, persona_name=persona)
    collected = []
    stop_evt = threading.Event()

    def ocb(msg):
        collected.append(str(msg))

    def scb(msg):
        pass  # 系统输出（任务清单等）不直接回发微信

    def _remote_confirm(message):
        # 微信端没有桌面确认框：非主人/待确认的危险操作一律拒绝
        print(f"[微信] 已拦截待确认操作: {message}")
        return False

    base_tools = Tools(mem,
                       confirm_callback=(lambda _m: True) if is_owner else _remote_confirm,
                       output_callback=ocb,
                       task_scheduler=None,
                       gui=None)
    base_tools.subagent_callback = lambda kind, payload: None
    base_tools.subagent_depth = 0
    base_tools.subagent_id = None
    base_tools.subagent_stop_event = stop_evt
    base_tools.ask_registry = None
    base_tools.ask_push = lambda payload: None
    chat_tools = base_tools if is_owner else GuestTools(base_tools)
    skill_manager = SkillManager(getattr(fresh, "skills_dirs", ["./skills"]))
    agent = AIAgent(fresh, mem, chat_tools, skill_manager=skill_manager)
    agent.output_callback = ocb
    if workflow_callback:
        try:
            from workflow_narrator import WorkflowNarrator
            agent.system_output_callback = WorkflowNarrator(
                workflow_callback,
                enabled=bool(getattr(fresh, "chat_wechat_show_workflow", True)),
                full=bool(getattr(fresh, "chat_wechat_workflow_full", False)) and is_owner,
            ).callback
        except Exception:
            agent.system_output_callback = scb
    else:
        agent.system_output_callback = scb
    agent.stop_event = stop_evt
    agent.output_target = destination
    agent.access_role = "owner" if is_owner else "guest"
    agent.personality_prompt = ((agent.personality_prompt or "") + "\n\n"
                                + (OWNER_NOTICE if is_owner else GUEST_NOTICE))

    try:
        agent.run(prompt)
    except Exception as e:
        return "", f"AI 处理出错: {e}"
    finally:
        try:
            mem.shutdown()
        except Exception:
            pass
    return "\n".join(collected).strip(), None


def _handle_message_event(data: dict):
    """处理 miloto 推送的 message 事件（微信消息）。"""
    msg_type = data.get("message_type")          # private / group
    user_id = data.get("user_id")
    group_id = data.get("group_id")
    message = data.get("message", [])
    raw = data.get("raw_message", "")
    _sinfo = data.get("sender") or {}
    _sname = str(_sinfo.get("card") or _sinfo.get("nickname") or user_id or "")

    # 提取文本 + 图片路径
    text_parts = []
    image_paths = []
    at_me = False
    for seg in message:
        if not isinstance(seg, dict):
            continue
        if seg.get("type") == "text":
            text_parts.append(seg.get("data", {}).get("text", ""))
        elif seg.get("type") == "image":
            url = seg.get("data", {}).get("url") or seg.get("data", {}).get("file")
            if url:
                image_paths.append(url)
        elif seg.get("type") == "at":
            at_me = True
    text = "".join(text_parts).strip()

    if not text and not image_paths:
        return

    # 白名单 / 群聊 @ 或自定义触发词
    try:
        from config import config as _cfg
        wl = str(getattr(_cfg, "chat_wechat_whitelist", "") or "").strip()
        if wl:
            allowed = {x.strip() for x in re.split(r"[,;]", wl) if x.strip()}
            if str(user_id) not in allowed:
                return
        if msg_type != "group" and not bool(getattr(_cfg, "chat_wechat_reply_private", True)):
            return
        if msg_type == "group":
            triggered = bool(at_me)
            triggers = getattr(_cfg, "chat_wechat_triggers", []) or []
            if isinstance(triggers, str):
                triggers = [x.strip() for x in re.split(r"[,;]", triggers) if x.strip()]
            low = text.lower()
            hit = [t for t in triggers if str(t) and str(t).lower() in low]
            if hit and not triggered:
                triggered = True
                for t in hit:
                    text = re.sub(re.escape(str(t)), "", text, flags=re.I)
                text = text.strip()
            if getattr(_cfg, "chat_wechat_group_at", True) and not triggered:
                return
    except Exception:
        pass

    # 指令面板：/help、/clear 等直接处理，不进入 AI
    try:
        from permissions import is_owner_wechat
        _owner = is_owner_wechat(user_id)
    except Exception:
        _owner = False
    try:
        from chat_commands import handle_command
        _cmd_reply = handle_command(
            text, platform="微信", user_id=str(user_id),
            chat=f"微信群({group_id})" if msg_type == "group" else f"微信私聊({user_id})",
            is_owner=_owner, is_group=(msg_type == "group"))
    except Exception:
        _cmd_reply = None
    if _cmd_reply:
        _emit("wx_ai", _cmd_reply)
        if msg_type == "group" and group_id:
            send_group_msg(group_id, _cmd_reply)
        elif user_id:
            send_private_msg(user_id, _cmd_reply)
        return

    # 组装给 AI 的输入
    if msg_type == "group":
        prefix = f"[来自微信群:{group_id} 用户:{user_id}（{_sname}）的消息]"
    else:
        prefix = f"[来自微信私聊:{user_id}（{_sname}）的消息]"
    prompt = f"{prefix} {text}"
    if image_paths:
        prompt += f"\n用户发送了 {len(image_paths)} 张图片，路径：{', '.join(image_paths)}"
    _emit("wx_user", prompt)

    persona = "TGAI"
    try:
        from config import config
        persona = getattr(config, "current_personality", "TGAI") or "TGAI"
    except Exception:
        pass

    _dest = f"微信群({group_id})" if msg_type == "group" else f"微信私聊({user_id})"

    def _wf(text):
        try:
            if msg_type == "group":
                _send_api("send_group_msg", {"group_id": group_id, "message": text})
            else:
                _send_api("send_private_msg", {"user_id": user_id, "message": text})
        except Exception:
            pass

    reply, err = _run_agent_collect(prompt, persona, is_owner=_owner, destination=_dest,
                                    workflow_callback=_wf)
    if err:
        reply = err
    if not reply:
        return

    # 回发微信
    _emit("wx_ai", reply)
    if msg_type == "group" and group_id:
        send_group_msg(group_id, reply)
    elif user_id:
        send_private_msg(user_id, reply)


# ==================== WebSocket 服务端 ====================
async def _handler(websocket, path=None):
    global _ws
    # 读取客户端 self_id（miloto 在 X-Self-ID 头里带）
    global _self_id
    try:
        # websockets 16.x：ServerConnection.request.headers 是请求头
        sid = websocket.request.headers.get("X-Self-ID")
        if sid:
            _self_id = sid
    except Exception:
        pass

    with _ws_lock:
        _ws = websocket
    print(f"[微信OneBot] miloto 已连接 (self_id={_self_id})")

    try:
        async for raw in websocket:
            try:
                data = json.loads(raw)
            except json.JSONDecodeError:
                continue
            post_type = data.get("post_type")
            if post_type == "message":
                # 微信消息 → AI 处理（放线程池，不阻塞 WS 读循环）
                def _process_message(_data):
                    with _ai_busy:
                        _handle_message_event(_data)
                threading.Thread(
                    target=_process_message, args=(data,), daemon=True).start()
            elif post_type == "meta_event":
                pass  # lifecycle / heartbeat，忽略
            # 其余（API 响应）忽略
    except websockets.exceptions.ConnectionClosed:
        pass
    except Exception as e:
        print(f"[微信OneBot] 连接异常: {e}")
    finally:
        with _ws_lock:
            if _ws is websocket:
                _ws = None
        print("[微信OneBot] miloto 已断开")


def start(port: int = 19777) -> bool:
    """启动 OneBot WebSocket 服务端。"""
    global _server, _thread, _loop, _running
    with _lock:
        if _running:
            return True
        _running = True

    def _run():
        global _loop, _server, _running
        _loop = asyncio.new_event_loop()
        asyncio.set_event_loop(_loop)

        async def _serve():
            global _server
            # websockets 16.x：serve 是异步上下文管理器，须在运行中的事件循环内 await
            async with websockets.serve(
                    _handler, "127.0.0.1", port,
                    max_size=100 * 1024 * 1024) as srv:
                _server = srv
                print(f"[微信OneBot] OneBot 服务端已启动: ws://127.0.0.1:{port}")
                await asyncio.Future()  # 永久运行，直到 stop() 关闭

        try:
            _loop.run_until_complete(_serve())
        except Exception as e:
            print(f"[微信OneBot] 服务端启动失败: {e}")
        finally:
            _running = False
            try:
                _loop.close()
            except Exception:
                pass
            _loop = None
            _server = None

    _thread = threading.Thread(target=_run, daemon=True, name="wechat-onebot")
    _thread.start()
    # 等待端口就绪
    for _ in range(50):
        if _server is not None:
            return True
        time.sleep(0.1)
    return _server is not None


def stop():
    """停止 OneBot WebSocket 服务端。"""
    global _server, _thread, _loop, _running, _ws
    with _lock:
        if not _running:
            return
        _running = False
    with _ws_lock:
        ws = _ws
        _ws = None
    if ws is not None and _loop is not None:
        try:
            asyncio.run_coroutine_threadsafe(ws.close(), _loop).result(timeout=3)
        except Exception:
            pass
    if _server is not None and _loop is not None:
        try:
            # 关闭 server 会退出 async with，从而结束 run_until_complete
            asyncio.run_coroutine_threadsafe(_server.close(), _loop).result(timeout=3)
        except Exception:
            pass
    if _thread is not None:
        try:
            _thread.join(timeout=3)
        except Exception:
            pass
    _server = None
    _thread = None
    print("[微信OneBot] 服务端已停止")