# -*- coding: utf-8 -*-
"""微信客户端轮询接入（wechatauto）

参考 D:\\tgai_nlp\\TGAI GO\\tools\\wx_bot.py 的已验证方案：
  - 只读微信本地数据库（WeChatDB），不注入微信进程；
  - 按 sort_seq 水位轮询群聊/私聊新消息；
  - 群聊只回复 @ 机器人的消息，私聊可配置为每条都回；
  - 用 wechatauto.WeChat.SendMsg 通过微信窗口发送回复。

与 TG HELPER 的 AI 对接：
  - 复用 wechat_onebot._run_agent_collect，走 TG HELPER 的 AIAgent / Tools / 人格；
  - 通过 event_callback 把消息同步到 Web UI（qq_user/wx_user、qq_ai/wx_ai）。

该模块懒加载 wechatauto，避免 TG HELPER 启动时因微信未登录而失败。
"""
from __future__ import annotations

import os
import re
from datetime import datetime
import threading
import time
import traceback

_running = False
_thread = None
_stop_event = threading.Event()
_db = None
_wx = None
_error = ""
_watch = {}
_water = {}
_my_wxid = ""
_event_callback = None
_ai_busy = threading.Lock()   # 同一时刻只处理一条微信消息
_started_at = 0
LOG_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "wechat_wechatauto.log")

DEFAULT_TRIGGERS = ["@TGAI", "@tgai", "@机器人", "@小助手", "@AI小助手"]
DEFAULT_NICKS = ["TGAI", "机器人", "小助手"]
POLL_SEC = 5.0
RESCAN_SEC = 60.0
REPLY_MAX_CHARS = 500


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


def _log(msg):
    line = "[%s] %s" % (time.strftime("%m-%d %H:%M:%S"), msg)
    print("[微信wechatauto] " + line)
    try:
        with open(LOG_FILE, "a", encoding="utf-8") as f:
            f.write(line + "\n")
    except Exception:
        pass


def is_running():
    return bool(_running)


def is_connected():
    return bool(_db is not None and _wx is not None)


def get_status():
    return {
        "backend": "wechatauto",
        "running": bool(_running),
        "connected": bool(is_connected()),
        "error": _error,
        "chats": len(_watch),
        "started_at": _started_at,
    }


def _cfg(name, default=None):
    try:
        from config import config
        return getattr(config, name, default)
    except Exception:
        return default


def _cfg_list(name, default):
    v = _cfg(name, default)
    if isinstance(v, list):
        return [str(x).strip() for x in v if str(x).strip()]
    if isinstance(v, str):
        return [x.strip() for x in re.split(r"[,;]", v) if x.strip()]
    return list(default)


_name_cache = {}


def _wx_display_name(db, sender):
    sender = str(sender or "")
    if not sender:
        return ""
    if sender in _name_cache:
        return _name_cache[sender]
    name = sender
    try:
        name = str(db.get_nickname(sender) or sender)
    except Exception:
        pass
    _name_cache[sender] = name
    return name


def _strip_group_prefix(content, sender):
    """群里 content 形如 'wxid_xxx:\n正文'，剥掉前缀。"""
    if not content:
        return ""
    i = content.find("\n")
    if i > 0 and content[:i].strip().endswith(":") and len(content[:i]) < 80:
        return content[i + 1:].strip()
    if sender and content.startswith(sender + ":"):
        return content[len(sender) + 1:].strip()
    return content.strip()


def _discover(db):
    """返回 {chat_id: 显示名}。默认全部群聊 + 私聊，可按配置限制。"""
    out = {}
    mode = str(_cfg("chat_wechat_watch_mode", "all") or "all").lower()
    skip = _cfg_list("chat_wechat_watch_skip", [])
    try:
        for g in db.get_groups():
            u = str(g.get("username") or g.get("wxid") or "")
            if not u.endswith("@chatroom"):
                continue
            nm = str(g.get("name") or g.get("nickname") or u)
            if any(sk and sk in nm for sk in skip):
                continue
            out[u] = nm
    except Exception as e:
        _log("扫描群聊失败: %s" % e)
    if mode == "all":
        try:
            for c in db.list_message_chats():
                u = str(c.get("username") or "")
                if not u or u.endswith("@chatroom"):
                    continue
                if u in ("weixin", "newsapp", "filehelper", "floatbottle",
                         "medianote", "fmessage", "notifymessage") or u.startswith("gh_"):
                    continue
                nm = str(c.get("name") or u)
                if any(sk and sk in nm for sk in skip):
                    continue
                out[u] = nm
        except Exception as e:
            _log("扫描私聊失败: %s" % e)
    return out


def _detect_my_wxid(db):
    """从任意私聊会话反推本机 wxid，用于防自环。"""
    try:
        for c in db.list_message_chats():
            u = str(c.get("username") or "")
            if not u.startswith("wxid_"):
                continue
            ms = db.get_messages(u, limit=20)
            senders = {str(m.get("sender_username") or "") for m in ms}
            senders.discard("")
            other = {s for s in senders if s != u}
            if len(other) == 1:
                return other.pop()
    except Exception:
        pass
    return ""


def _init_water(db):
    water = {}
    for gid in list(_watch):
        try:
            ms = db.get_messages(gid, limit=1)
            water[gid] = (ms[0].get("sort_seq") or 0) if ms else 0
        except Exception:
            water[gid] = 0
    return water


def list_chats(kind: str = "all", limit: int = 200, with_activity: bool = False) -> str:
    """供 AI 工具调用：列出微信群和好友（只读）。kind=all/groups/friends，with_activity=附带群最新消息时间"""
    global _db
    if not _running or _db is None:
        return "ERROR: 微信机器人未启动或数据库未就绪"
    kind = str(kind or "all").strip().lower()
    if kind not in ("all", "groups", "friends", "group", "friend"):
        return "ERROR: kind 必须是 all/groups/friends"
    try:
        limit = max(1, min(int(limit or 200), 500))
    except Exception:
        limit = 200
    try:
        conn = _db._contact_conn()
        if conn is None:
            return "ERROR: 微信联系人数据库不可用"
        groups = []
        friends = []
        if kind in ("all", "groups", "group"):
            rows = conn.execute(
                "SELECT username, nick_name, remark FROM contact "
                "WHERE username LIKE '%@chatroom' ORDER BY nick_name LIMIT ?",
                (limit,)).fetchall()
            for r in rows:
                u = r["username"]
                extra = ""
                if with_activity:
                    try:
                        ms = _db.get_messages(u, limit=1) or []
                        ts = 0
                        for m in ms:
                            try:
                                v = int(m.get("sort_seq") or 0)
                                if v > 10_000_000_000:
                                    v //= 1000
                                ts = max(ts, v)
                            except Exception:
                                pass
                        if ts:
                            extra = f" 最新：{datetime.fromtimestamp(ts).strftime('%m-%d %H:%M')}（{max(0, int((time.time()-ts)/60))}分钟前）"
                        else:
                            extra = " 最新：无"
                    except Exception:
                        extra = " 最新：查询失败"
                groups.append((r["remark"] or r["nick_name"] or u, u, extra))
        if kind in ("all", "friends", "friend"):
            rows = conn.execute(
                "SELECT username, nick_name, remark FROM contact "
                "WHERE username NOT LIKE '%@chatroom' AND username NOT LIKE '@%' "
                "ORDER BY nick_name LIMIT ?", (limit,)).fetchall()
            for r in rows:
                friends.append((r["remark"] or r["nick_name"] or r["username"],
                                r["username"]))
        lines = [f"SUCCESS: 微信群 {len(groups)} 个，好友 {len(friends)} 个（最多显示 {limit} 个/类）"]
        if groups:
            lines.append("\n【群聊】")
            lines.extend(f"- {n}（{u}）{extra}" for n, u, extra in groups)
        if friends:
            lines.append("\n【好友】")
            lines.extend(f"- {n}（{u}）" for n, u in friends)
        out = "\n".join(lines)
        return out if len(out) <= 9000 else out[:9000] + "\n…（列表过长已截断）"
    except Exception as e:
        return f"ERROR: 读取微信聊天列表失败: {e}"


def get_chat_history(who: str, count: int = 50) -> str:
    """供 AI 工具调用：读取某个微信群/联系人的最近聊天记录。"""
    global _db
    if not _running or _db is None:
        return "ERROR: 微信机器人未启动或数据库未就绪"
    who = str(who or "").strip()
    if not who:
        return "ERROR: 未指定微信群名或联系人备注"
    try:
        count = max(1, min(int(count or 50), 300))
    except Exception:
        count = 50
    try:
        username = who
        hits = _db.search_contact(who)
        if hits:
            username = hits[0].get("username") or who
        msgs = _db.get_messages(username, limit=count) or []
        # 有些库按倒序返回，按时间升序整理
        try:
            msgs = sorted(msgs, key=lambda m: int(m.get("sort_seq") or 0))
        except Exception:
            pass
        lines = []
        for m in msgs[-count:]:
            sender = str(m.get("sender_username") or "")
            name = _wx_display_name(_db, sender) if sender else "系统"
            typ = str(m.get("type") or "消息")
            content = str(m.get("content") or "")
            content = _strip_group_prefix(content, sender) if sender else content
            if typ != "文本":
                low = content.lower()
                if "<img" in low or typ == "图片":
                    content = "[图片]"
                elif "<appmsg" in low or "文件" in typ or "file" in low:
                    title = re.search(r"<title>(.*?)</title>", content, re.S)
                    content = "[文件/链接]" + (title.group(1)[:80] if title else "")
                elif typ in ("语音", "视频"):
                    content = f"[{typ}]"
                else:
                    content = f"[{typ}]"
            content = re.sub(r"\s+", " ", content).strip()
            if len(content) > 300:
                content = content[:300] + "…"
            ts = m.get("create_time") or m.get("time") or m.get("sort_seq")
            stamp = ""
            try:
                v = int(ts)
                if v > 10_000_000_000:
                    v //= 1000
                stamp = datetime.fromtimestamp(v).strftime("%m-%d %H:%M")
            except Exception:
                pass
            lines.append(f"[{stamp}] {name}: {content}" if stamp else f"{name}: {content}")
        if not lines:
            return f"SUCCESS: {who} 最近没有可读取的文本聊天记录"
        header = f"SUCCESS: {who}（{username}）最近 {len(lines)} 条聊天记录：\n"
        text = header + "\n".join(lines)
        if len(text) > 9000:
            text = text[:9000] + "\n…（记录过长已截断）"
        return text
    except Exception as e:
        return f"ERROR: 读取微信聊天记录失败: {e}"


def send_message(who: str, content: str) -> str:
    """供 AI 工具调用：向指定微信群/联系人发送文本、图片、文件。"""
    global _wx
    if not _running or _wx is None:
        return "ERROR: 微信机器人未启动（请在 设置→QQ→微信机器人 中启动，并保持微信主窗口打开）"
    who = str(who or "").strip() or str(getattr(_wx, "who", "") or "")
    content = str(content or "")
    if not who:
        return "ERROR: 未指定微信目标（群名或联系人备注）"
    if not content:
        return "ERROR: 微信消息内容为空"
    _log("工具请求发送微信消息 [%s]：%s" % (who, content[:120]))
    try:
        ok = _send_reply(_wx, content, who)
        return "SUCCESS: 微信消息已发送" if ok else "ERROR: 微信发送失败（查看 wechat_wechatauto.log）"
    except Exception as e:
        _log("工具发送微信失败 [%s]: %s" % (who, e))
        return f"ERROR: 微信发送异常: {e}"


def send_image(who: str, image_path: str, message: str = "") -> str:
    """供 AI 工具调用：向指定微信群/联系人发送本地图片。"""
    if not _running or _wx is None:
        return "ERROR: 微信机器人未启动（请在 设置→QQ→微信机器人 中启动，并保持微信主窗口打开）"
    who = str(who or "").strip() or str(getattr(_wx, "who", "") or "")
    path = os.path.abspath(os.path.expanduser(str(image_path or "").strip()))
    if not who:
        return "ERROR: 未指定微信目标（群名或联系人备注）"
    if not os.path.isfile(path):
        return f"ERROR: 图片不存在: {path}"
    _log("工具请求发送微信图片 [%s]：%s" % (who, path))
    content = (str(message or "").strip() + f"\n[IMAGE:{path}]").strip()
    try:
        ok = _send_reply(_wx, content, who)
        return f"SUCCESS: 微信图片已发送: {path}" if ok else "ERROR: 微信图片发送失败（查看 wechat_wechatauto.log）"
    except Exception as e:
        _log("工具发送微信图片失败 [%s]: %s" % (who, e))
        return f"ERROR: 微信图片发送异常: {e}"


def send_file(who: str, file_path: str, message: str = "") -> str:
    """供 AI 工具调用：向指定微信群/联系人发送本地文件。"""
    if not _running or _wx is None:
        return "ERROR: 微信机器人未启动（请在 设置→QQ→微信机器人 中启动，并保持微信主窗口打开）"
    who = str(who or "").strip() or str(getattr(_wx, "who", "") or "")
    path = os.path.abspath(os.path.expanduser(str(file_path or "").strip()))
    if not who:
        return "ERROR: 未指定微信目标（群名或联系人备注）"
    if not os.path.isfile(path):
        return f"ERROR: 文件不存在: {path}"
    _log("工具请求发送微信文件 [%s]：%s" % (who, path))
    content = (str(message or "").strip() + f"\n[FILE:{path}]").strip()
    try:
        ok = _send_reply(_wx, content, who)
        return f"SUCCESS: 微信文件已发送: {path}" if ok else "ERROR: 微信文件发送失败（查看 wechat_wechatauto.log）"
    except Exception as e:
        _log("工具发送微信文件失败 [%s]: %s" % (who, e))
        return f"ERROR: 微信文件发送异常: {e}"


def _bring_wechat_front(wx):
    """强制把微信主窗口恢复到前台，绕过 ensure_visible 的 15 秒缓存。

    实测：连续发送时第二条消息可能被用户切到 Explorer/QQ，ensure_visible 因缓存
    直接返回 True，随后点击落点跑到别的窗口，附件发送被跳过。
    """
    try:
        gui = wx._gui
        gui._last_visible_ok = False   # 让 wechatauto 重新扫描/置前
        ok = gui.bring_to_front(keep_topmost=True)
        time.sleep(0.5)
        return bool(ok)
    except Exception as e:
        _log("微信置前失败: %s" % e)
        return False


def _send_file_robust(wx, path, who):
    """发送非图片文件：比 wechatauto 默认多等一会，并用数据库回读确认。

    wechatauto 的 send_file(verify=False) 对非图片文件只粘贴 2 秒就回车，
    不会检测文件卡片是否真的插入；这里延长等待并轮询数据库，失败重试一次。
    """
    gui = wx._gui
    try:
        from wechatauto.guia import VK_A, VK_DELETE, VK_V, VK_RETURN
    except Exception:
        VK_A, VK_DELETE, VK_V, VK_RETURN = 0x41, 0x2E, 0x56, 0x0D
    try:
        if not _bring_wechat_front(wx):
            _log("文件发送失败：微信无法置前")
            return False
        if not gui.ensure_visible():
            _log("文件发送失败：微信窗口不可见")
            return False
        if who:
            if not gui._open_chat_and_settle(who):
                _log("文件发送失败：无法打开会话 %s" % who)
                return False
        before = gui._target_seq(who) if hasattr(gui, "_target_seq") else 0
        box = gui.get_input_box()
        if not box:
            _log("文件发送失败：输入框未定位")
            return False
        for attempt in range(2):
            _bring_wechat_front(wx)
            if not gui.focus_input(box):
                continue
            if not gui.copy_files_to_clipboard([path]):
                _log("文件发送失败：写入剪贴板失败")
                return False
            time.sleep(0.5)
            gui._input.key(VK_A, ctrl=True)
            gui._input.key(VK_DELETE)
            gui._input.key(VK_V, ctrl=True)
            # 非图片文件卡片比图片慢，等 4 秒再回车
            time.sleep(4.0)
            gui._input.key(VK_RETURN)
            time.sleep(2.0)
            try:
                if gui._verify_attachment_sent(path, who, before):
                    return True
            except Exception as e:
                _log("文件发送校验异常: %s" % e)
            _log("文件发送未确认（第 %d 次），重试" % (attempt + 1))
            time.sleep(1.0)
        return False
    except Exception as e:
        _log("文件发送异常: %s" % e)
        return False


def _send_reply(wx, text, name, is_group=False, sender=""):
    """发送文本；支持 [IMAGE:路径] / [FILE:路径] 标记。

    注意：不要给 SendMsg 传 at=sender。sender 是 wxid，而微信 @ 弹层显示的是昵称，
    按 wxid 匹配会失败（参考 wx_bot.py 也是直接 SendMsg(text, name)，不传 at）。
    """
    text = str(text or "")
    images = re.findall(r"\[IMAGE:([^\]]+)\]", text)
    files = re.findall(r"\[FILE:([^\]]+)\]", text)
    clean = re.sub(r"\[(?:IMAGE|FILE):[^\]]+\]", "", text).strip()
    attachment_ok = True
    text_ok = True
    for p in images:
        path = os.path.abspath(os.path.expanduser(p.strip()))
        if not os.path.isfile(path):
            _log("发送图片失败：文件不存在 %s" % path)
            attachment_ok = False
            continue
        try:
            _bring_wechat_front(wx)
            resp = wx._gui.send_image(path, who=name)
            if resp:
                _log("图片已发送 [%s]: %s" % (name, path))
            else:
                attachment_ok = False
                _log("发送图片失败 %s: %s" % (path, resp))
        except Exception as e:
            attachment_ok = False
            _log("发送图片异常 %s: %s" % (path, e))
    for p in files:
        path = os.path.abspath(os.path.expanduser(p.strip()))
        if not os.path.isfile(path):
            _log("发送文件失败：文件不存在 %s" % path)
            attachment_ok = False
            continue
        try:
            if path.lower().endswith((".png", ".jpg", ".jpeg", ".gif", ".bmp", ".webp")):
                _bring_wechat_front(wx)
                resp = wx._gui.send_image(path, who=name)
            else:
                resp = _send_file_robust(wx, path, name)
            if resp:
                _log("文件已发送 [%s]: %s" % (name, path))
            else:
                attachment_ok = False
                _log("发送文件失败 %s: %s" % (path, resp))
        except Exception as e:
            attachment_ok = False
            _log("发送文件异常 %s: %s" % (path, e))
    if clean:
        _bring_wechat_front(wx)
        resp = wx.SendMsg(clean, name)
        if not resp:
            text_ok = False
            _log("发送文本失败 [%s]: %s" % (name, resp))
    try:
        wx._gui.restore_zorder()
        wx._gui.restore_blockers()
    except Exception:
        pass
    return bool(attachment_ok and text_ok)


def _run():
    global _running, _db, _wx, _error, _watch, _water, _my_wxid, _started_at
    try:
        # 关闭 wechatauto 的拟人节奏/节流：随机点击、打字延迟、跨进程写节流都会拖慢
        # 文件发送并增加窗口被切走的风险；必须在首次 import wechatauto 之前设置。
        os.environ["WECHATAUTO_RHYTHM"] = "off"
        from wechatauto import WeChatDB, WeChat
        try:
            from wechatauto import rhythm
            rhythm.set_profile("off")
        except Exception:
            pass
        _log("wechatauto 拟人节奏已关闭（WECHATAUTO_RHYTHM=off）")
        _log("正在解密微信数据库…")
        db = WeChatDB()
        _log("微信数据库已就绪")
        wx = WeChat(db=db)
        _db, _wx = db, wx
        _my_wxid = _detect_my_wxid(db)
        _watch = _discover(db)
        if not _watch:
            raise RuntimeError("没有可监听的微信会话")
        _water = _init_water(db)
        _started_at = time.time()
        _error = ""
        _log("已接管微信客户端；监听 %d 个会话，轮询 %.1fs" % (len(_watch), POLL_SEC))
        _emit("wx_status", "微信机器人已连接，监听 %d 个会话" % len(_watch))
        last_scan = time.time()
        while not _stop_event.is_set():
            try:
                if time.time() - last_scan > RESCAN_SEC:
                    last_scan = time.time()
                    fresh = _discover(db)
                    for gid, nm in fresh.items():
                        if gid not in _watch:
                            _watch[gid] = nm
                            try:
                                ms = db.get_messages(gid, limit=1)
                                _water[gid] = (ms[0].get("sort_seq") or 0) if ms else 0
                            except Exception:
                                _water[gid] = 0
                            _log("新会话纳入监听: %s" % nm)
                for gid, name in list(_watch.items()):
                    if _stop_event.is_set():
                        break
                    try:
                        msgs = db.get_new_messages(gid, since_seq=_water.get(gid, 0), limit=50)
                    except Exception as e:
                        _log("读取消息失败 %s: %s" % (name, e))
                        continue
                    for m in msgs or []:
                        if _stop_event.is_set():
                            break
                        try:
                            seq = m.get("sort_seq") or 0
                            if seq <= _water.get(gid, 0):
                                continue
                            _water[gid] = max(_water.get(gid, 0), seq)
                            if m.get("type") != "文本":
                                continue
                            sender = str(m.get("sender_username") or "")
                            raw = str(m.get("content") or "")
                            if sender and _my_wxid and sender == _my_wxid:
                                continue
                            is_group = str(gid).endswith("@chatroom")
                            body = _strip_group_prefix(raw, sender) if is_group else raw.strip()
                            if not body:
                                continue
                            wl = str(_cfg("chat_wechat_whitelist", "") or "").strip()
                            if wl:
                                allowed = {x.strip() for x in re.split(r"[,;]", wl) if x.strip()}
                                if sender not in allowed:
                                    continue
                            triggers = _cfg_list("chat_wechat_triggers", DEFAULT_TRIGGERS)
                            nicks = _cfg_list("chat_wechat_bot_nicks", DEFAULT_NICKS)
                            if is_group:
                                low = body.lower()
                                hit = any(t.lower() in low for t in triggers) or \
                                      any(("@" + n).lower() in low for n in nicks)
                            else:
                                hit = bool(_cfg("chat_wechat_reply_private", True))
                            if not hit:
                                continue
                            clean = body
                            for t in triggers:
                                clean = re.sub(re.escape(t), "", clean, flags=re.I)
                            for n in nicks:
                                clean = re.sub(re.escape("@" + n), "", clean, flags=re.I)
                            clean = clean.strip()
                            if not clean:
                                continue
                            try:
                                from permissions import is_owner_wechat
                                _owner = is_owner_wechat(sender)
                            except Exception:
                                _owner = False
                            try:
                                from chat_commands import handle_command
                                _cmd_reply = handle_command(
                                    clean, platform="微信", user_id=sender, chat=name,
                                    is_owner=_owner, is_group=is_group)
                            except Exception as _ce:
                                _cmd_reply = None
                                _log("指令处理失败: %s" % _ce)
                            if _cmd_reply:
                                _emit("wx_user", clean)
                                _emit("wx_ai", _cmd_reply)
                                try:
                                    if _send_reply(wx, _cmd_reply, name, is_group, sender):
                                        _log("指令已回复 [%s]: %s" % (name, clean[:40]))
                                    else:
                                        _log("指令发送未确认 [%s]: %s" % (name, clean[:40]))
                                except Exception as e:
                                    _log("指令发送失败 [%s]: %s" % (name, e))
                                continue
                            prefix = (f"[来自微信群:{name} 用户:{sender}（{_wx_display_name(db, sender)}）的消息]"
                                      if is_group else f"[来自微信私聊:{sender}（{_wx_display_name(db, sender)}）的消息]")
                            prompt = (prefix + " " + clean +
                                      "\n[微信通道提示：要发图片必须调用 send_wechat_image；"
                                      "要发文件必须调用 send_wechat_file（或用 send_wechat_message 带 "
                                      "[IMAGE:]/[FILE:]）；只输出文字不会产生附件]")
                            _log("收到 [%s] %s: %s" % (name, sender[:24], clean[:80]))
                            _emit("wx_user", prompt)
                            with _ai_busy:
                                from wechat_onebot import _run_agent_collect
                                _dest = (f"微信群({name})" if is_group
                                         else f"微信私聊({sender})")

                                def _wf(text):
                                    try:
                                        _send_reply(wx, text, name, is_group, sender)
                                    except Exception:
                                        pass

                                reply, err = _run_agent_collect(
                                    prompt, str(_cfg("current_personality", "TGAI") or "TGAI"),
                                    is_owner=_owner, destination=_dest,
                                    workflow_callback=_wf)
                            if err:
                                reply = err
                            if not reply:
                                continue
                            reply = re.sub(r"\s*\n+\s*", " ", str(reply)).strip()
                            lim = int(_cfg("chat_wechat_reply_max_chars", REPLY_MAX_CHARS) or REPLY_MAX_CHARS)
                            if len(reply) > lim:
                                reply = reply[:lim].rstrip() + "…"
                            _emit("wx_ai", reply)
                            if os.environ.get("TG_WECHAT_DRY") == "1":
                                _log("[DRY 不发送] %s" % reply[:100])
                            else:
                                try:
                                    if _send_reply(wx, reply, name, is_group=is_group, sender=sender):
                                        _log("已回复 [%s]: %s" % (name, reply[:80]))
                                    else:
                                        _log("发送未确认 [%s]: %s" % (name, reply[:80]))
                                except Exception as e:
                                    _log("发送失败 [%s]: %s" % (name, e))
                        except Exception:
                            _log("处理单条消息异常:\n" + traceback.format_exc())
            except Exception:
                _log("轮询异常:\n" + traceback.format_exc())
            _stop_event.wait(POLL_SEC)
    except Exception as e:
        _error = str(e)
        _log("启动/运行失败: %s" % e)
        _running = False
    finally:
        _running = False
        _db = None
        _wx = None
        _watch = {}
        _water = {}


def start(port=None):
    """启动轮询线程；立即返回，初始化在后台完成。"""
    global _running, _thread, _error
    if _running:
        return True
    _stop_event.clear()
    _error = ""
    _running = True
    _thread = threading.Thread(target=_run, daemon=True, name="wechat-wechatauto")
    _thread.start()
    return True


def stop():
    global _running
    _stop_event.set()
    t = _thread
    if t is not None:
        try:
            t.join(timeout=4)
        except Exception:
            pass
    _running = False
