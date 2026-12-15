# -*- coding: utf-8 -*-
"""QQ 消息段解析工具。

统一支持：
- TGH 旧标记：[IMAGE:path] [FILE:path] [VOICE:path] [FACE:id] [AT:QQ号]
- OneBot / NapCat CQ 码：[CQ:at,qq=QQ号] [CQ:face,id=id] [CQ:image,file=...]
  [CQ:file,file=...] [CQ:record,file=...]（AI 常直接写 CQ 码；以前会被当普通文本发出）
- 群聊自动回复 @ 提问者：去掉正文开头与提问者昵称重复的纯文本 @昵称，避免出现
  “@JXW@JXW ...”；若消息里没有 @ 提问者则补一个 at 段。
"""
import os
import re


def _cq_unescape(s):
    return (str(s or "")
            .replace("&amp;", "&")
            .replace("&#91;", "[")
            .replace("&#93;", "]")
            .replace("&#44;", ","))


def _cq_params(paramstr):
    out = {}
    for part in str(paramstr or "").split(","):
        part = part.strip()
        if not part or "=" not in part:
            continue
        k, v = part.split("=", 1)
        out[k.strip()] = _cq_unescape(v.strip())
    return out


def _local_path(value):
    p = str(value or "").strip()
    if not p:
        return None
    abs_path = os.path.abspath(os.path.expanduser(p))
    return abs_path if os.path.isfile(abs_path) else None


def _url_or_local(value, allow_url=True):
    p = str(value or "").strip()
    if not p:
        return None
    if allow_url and p.startswith(("http://", "https://")):
        return p
    return _local_path(p)


def parse_message_to_segments(message):
    """把文本解析成 OneBot 消息段数组。"""
    message = "" if message is None else str(message)
    segments = []
    pattern = r'\[(IMAGE|FILE|VOICE|FACE|AT):([^\]]+)\]|\[CQ:([A-Za-z_]+)((?:,[^\]]*)?)\]'
    last_end = 0

    def add_text(t):
        if t:
            segments.append({"type": "text", "data": {"text": t}})

    for match in re.finditer(pattern, message, re.IGNORECASE):
        start, end = match.span()
        if start > last_end:
            add_text(message[last_end:start])
        tag, value, cq_tag, cq_params = match.groups()
        raw = match.group(0)
        if cq_tag is not None:
            ct = cq_tag.lower()
            params = _cq_params(cq_params)
            if ct == "at":
                qq = str(params.get("qq") or "").strip()
                if qq:
                    if qq.lower() in ("all", "全体", "全体成员"):
                        qq = "all"
                    segments.append({"type": "at", "data": {"qq": qq}})
                else:
                    add_text(raw)
            elif ct == "face":
                try:
                    segments.append({"type": "face", "data": {"id": int(params.get("id"))}})
                except Exception:
                    add_text(raw)
            elif ct == "image":
                filev = params.get("file") or params.get("url") or ""
                path = _url_or_local(filev, allow_url=True)
                if path:
                    segments.append({"type": "image", "data": {"file": path}})
                else:
                    add_text("[图片文件不存在: %s]" % filev if filev else raw)
            elif ct == "file":
                filev = params.get("file") or params.get("url") or ""
                path = _url_or_local(filev, allow_url=False)
                if path:
                    segments.append({"type": "file", "data": {"file": path}})
                else:
                    add_text("[文件不存在: %s]" % filev if filev else raw)
            elif ct == "record":
                filev = params.get("file") or params.get("url") or ""
                path = _url_or_local(filev, allow_url=True)
                if path:
                    segments.append({"type": "record", "data": {"file": path}})
                else:
                    add_text("[语音文件不存在: %s]" % filev if filev else raw)
            else:
                add_text(raw)
        else:
            tag = tag.upper()
            if tag == "IMAGE":
                abs_path = _local_path(value)
                if abs_path:
                    segments.append({"type": "image", "data": {"file": abs_path}})
                else:
                    add_text("[图片文件不存在: %s]" % value)
            elif tag == "FILE":
                abs_path = _local_path(value)
                if abs_path:
                    segments.append({"type": "file", "data": {"file": abs_path}})
                else:
                    add_text("[文件不存在: %s]" % value)
            elif tag == "VOICE":
                abs_path = _local_path(value)
                if abs_path:
                    segments.append({"type": "record", "data": {"file": abs_path}})
                else:
                    add_text("[语音文件不存在: %s]" % value)
            elif tag == "FACE":
                try:
                    segments.append({"type": "face", "data": {"id": int(value)}})
                except Exception:
                    add_text("[无效表情ID: %s]" % value)
            elif tag == "AT":
                qq = str(value or "").strip()
                if qq:
                    if qq.lower() in ("all", "全体", "全体成员"):
                        qq = "all"
                    segments.append({"type": "at", "data": {"qq": qq}})
                else:
                    add_text(raw)
        last_end = end
    if last_end < len(message):
        add_text(message[last_end:])
    if not segments:
        segments.append({"type": "text", "data": {"text": message}})
    return segments


def build_reply_segments(message, msg_type, user_id, sender_name=""):
    """构造 QQ 回复消息段（群聊自动 @ 提问者 + 去重）。"""
    segments = parse_message_to_segments(message)
    if msg_type == "group" and sender_name:
        sender = str(sender_name)
        # 去掉开头纯文本 "@提问者昵称"（AI 在自动 @ 之外又手写一遍时会出现 @JXW@JXW）
        while segments and segments[0].get("type") == "text":
            text = str(segments[0].get("data", {}).get("text") or "")
            m = re.match(r'^\s*@' + re.escape(sender) + r'(?:\s+|$)', text)
            if not m:
                break
            rest = text[m.end():]
            if rest:
                segments[0]["data"]["text"] = rest
            else:
                segments.pop(0)
    if msg_type == "group" and user_id:
        uid = str(user_id)
        has_at_me = any(s.get("type") == "at" and str(s.get("data", {}).get("qq")) == uid
                        for s in segments)
        if not has_at_me:
            segments.insert(0, {"type": "at", "data": {"qq": uid}})
    if not segments:
        segments.append({"type": "text", "data": {"text": ""}})
    return segments
