# -*- coding: utf-8 -*-
"""把 Agent 的工具调用进度压成几条 QQ/微信可读的“工作流”消息。

只发送工具名和开始/完成状态，不发送参数、结果、思考全文，避免刷屏和泄露。
"""
from __future__ import annotations

import re
import time


class WorkflowNarrator:
    def __init__(self, send, enabled=True, max_events=12, thinking_notice=True, full=False):
        self.send = send
        self.enabled = bool(enabled)
        self.max_events = int(max_events or 12)
        self.thinking_notice = thinking_notice
        self.full = bool(full)
        self._sent = 0
        self._thinking = False
        self._last_text = ""
        self._last_at = 0.0

    def _emit(self, text):
        if not self.enabled or not text:
            return
        if text == self._last_text and time.time() - self._last_at < 2.0:
            return
        if self._sent >= self.max_events:
            if self._sent == self.max_events:
                self._sent += 1
                self._safe_send("（工作流）…后续步骤省略")
            return
        self._sent += 1
        self._last_text = text
        self._last_at = time.time()
        self._safe_send(text)

    def _safe_send(self, text):
        try:
            self.send(text)
        except Exception:
            pass

    @staticmethod
    def _short(value, limit=480):
        text = re.sub(r"\s+", " ", str(value or "")).strip()
        return text if len(text) <= limit else text[:limit] + "…"

    def callback(self, message):
        if not self.enabled:
            return
        s = str(message or "").strip()
        if not s:
            return
        if s.startswith("[CLEAR_THINK_MARKERS]"):
            self._thinking = False
            return
        if s.startswith(("[MSG_STREAM]", "[THINK_STREAM]")):
            if self.thinking_notice and not self._thinking:
                self._thinking = True
                self._emit("（工作流）💭 正在分析…")
            return
        if s.startswith("[THINK]"):
            if self.full:
                body = s[len("[THINK]"):]
                body = body.replace("[/THINK]", "").strip()
                if body:
                    self._emit("（工作流·思考）" + self._short(body))
            return
        if s.startswith("[TODO]"):
            if self.full:
                body = s[len("[TODO]"):].replace("[/TODO]", "").strip()
                if body:
                    self._emit("（工作流·任务）" + self._short(body, 300))
            return
        if s.startswith("📊 本次任务使用统计"):
            return
        m = re.match(r"\[工具\]\s*([A-Za-z0-9_]+)", s)
        if m:
            self._thinking = False
            self._emit(f"（工作流）🔧 正在调用 {m.group(1)}")
            return
        m = re.match(r"\[工具调用\]\s*([A-Za-z0-9_]+)\s*→\s*([\s\S]*)", s)
        if m:
            self._thinking = False
            tool, result = m.group(1), m.group(2)
            if self.full and result.strip():
                self._emit(f"（工作流）✅ 完成 {tool}\n结果：{self._short(result)}")
            else:
                self._emit(f"（工作流）✅ 完成 {tool}")
            return
        m = re.match(r"\[工具调用\]\s*([A-Za-z0-9_]+)", s)
        if m:
            self._thinking = False
            self._emit(f"（工作流）✅ 完成 {m.group(1)}")
            return
        # 只放行短错误，不把工具结果/长文本发到群里
        if (s.startswith("⚠️") or "出错" in s or "失败" in s) and len(s) <= 160:
            self._emit(f"（工作流）{s}")
