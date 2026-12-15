# -*- coding: utf-8 -*-
"""QQ / 微信聊天指令面板。

在群里 @机器人 或私聊发 /help 即可看到指令列表。
未知的 /xxx 不拦截，仍然交给 AI（例如 /plan）。
"""
from __future__ import annotations

import os
import re

from config import config
from memory import Memory


def _clean(text: str) -> str:
    s = str(text or "").strip()
    s = re.sub(r"^(\[CQ:at[^\]]+\]\s*)+", "", s)
    s = re.sub(r"^@\S+\s*", "", s)
    return s.replace("／", "/").strip()


def parse(text: str):
    s = _clean(text)
    if not s.startswith("/"):
        return None
    parts = s.split()
    if not parts:
        return None
    return [parts[0].lower().lstrip("/")] + parts[1:]


def _persona():
    return str(getattr(config, "current_personality", "TGAI") or "TGAI")


def _help_text(is_owner: bool) -> str:
    lines = [
        "🤖 TGAI 指令面板",
        "",
        "/help — 显示本面板",
        "/status — 查看 QQ/微信接入状态",
        "/whoami — 查看你的身份",
        "/ping — 测试是否在线",
        "/memory — 查看当前记忆条数（仅主人）",
        "/clear — 清空当前短期记忆（仅主人，需二次确认）",
        "",
        "用法：/clear 会先提示确认，再发 /clear confirm 才执行。",
        "直接发普通消息即可聊天，不需要加指令前缀。",
    ]
    if not is_owner:
        lines.append("")
        lines.append("你是访客身份，仅主人可执行 /memory、/clear。")
    return "\n".join(lines)


def _status_text(platform: str, user_id: str, chat: str, is_owner: bool) -> str:
    try:
        from permissions import channel_status_text
        ch = channel_status_text(include_owner_ids=is_owner)
    except Exception as e:
        ch = f"（状态读取失败: {e}）"
    who = "主人" if is_owner else "访客"
    return (f"【TGAI 状态】\n平台：{platform}\n会话：{chat or '-'}\n"
            f"身份：{who}（{user_id or '-'}）\n人格：{_persona()}\n\n{ch}")


def _memory_text(is_owner: bool) -> str:
    if not is_owner:
        return "❌ 该指令仅限主人。"
    persona = _persona()
    mem = Memory(config.memory_dir, persona_name=persona)
    try:
        short = len(getattr(mem, "_short_term_lines", []) or [])
        size = 0
        try:
            size = os.path.getsize(mem.long_term_file) if os.path.exists(mem.long_term_file) else 0
        except Exception:
            pass
        return (f"【记忆】人格：{persona}\n短期记忆：{short} 条\n"
                f"长期记忆文件：{size} 字节\n目录：{mem.persona_dir}")
    finally:
        try:
            mem.shutdown()
        except Exception:
            pass


def _clear_text(args, is_owner: bool) -> str:
    if not is_owner:
        return "❌ 清空记忆仅限主人。"
    if not args or args[0].lower() not in ("confirm", "确认"):
        return ("⚠️ 将清空当前人格的全部短期记忆（含归档/向量）。\n"
                "确认请发送：/clear confirm")
    persona = _persona()
    mem = Memory(config.memory_dir, persona_name=persona)
    try:
        mem.backup_short_term() if getattr(mem, "short_term_file", None) and os.path.exists(mem.short_term_file) else None
        mem.clear_short_term()
        return f"✅ 已清空「{persona}」的短期记忆。"
    except Exception as e:
        return f"❌ 清空失败：{e}"
    finally:
        try:
            mem.shutdown()
        except Exception:
            pass


def handle_command(text: str, platform: str, user_id: str,
                   chat: str = "", is_owner: bool = False, is_group: bool = False):
    """返回要直接发送的指令结果；None 表示不是已知指令，交给 AI。"""
    parsed = parse(text)
    if not parsed:
        return None
    cmd, args = parsed[0], parsed[1:]
    aliases = {"帮助": "help", "状态": "status", "我是谁": "whoami",
               "记忆": "memory", "清空": "clear"}
    cmd = aliases.get(cmd, cmd)
    if cmd in ("help", "h", "?"):
        return _help_text(is_owner)
    if cmd == "status":
        return _status_text(platform, user_id, chat, is_owner)
    if cmd == "whoami":
        return ("你是主人。" if is_owner else "你是访客。") + f"\nID：{user_id or '-'}\n平台：{platform}"
    if cmd == "ping":
        return "pong 🏓"
    if cmd == "memory":
        return _memory_text(is_owner)
    if cmd in ("clear", "reset"):
        return _clear_text(args, is_owner)
    # 未知 /xxx 不拦截，交给 AI（保留 /plan 等能力）
    return None
