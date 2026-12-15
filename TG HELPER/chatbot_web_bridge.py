# -*- coding: utf-8 -*-
"""
Web 版 QQ 机器人适配器
======================
`QQBotHandler` 原本依赖 PyQt 主窗口对象（gui），提供 memory/tools/agent/
显示状态等能力。Web 版没有这个对象，本模块用 AIAgent + Memory + Tools
补一个无界面的适配层，让 QQ 机器人重新可用。

只负责“QQ 消息 -> Agent -> QQ 回复”这条链路，不参与 Web 聊天界面。
"""
from __future__ import annotations

import os
import re
import threading
from typing import List


class _FunSwitch:
    """让 QQ 管理器复用 Web 的“热闹模式”开关。"""

    def __init__(self, cfg):
        self.cfg = cfg

    def isChecked(self):
        return bool(getattr(self.cfg, "fun_mode_enabled", False))


class WebChatBotAdapter:
    """给 QQBotHandler 使用的无界面 GUI 适配器。"""

    def __init__(self, event_callback=None):
        from agent import AIAgent
        from config import AgentConfig
        from memory import Memory
        from skill_manager import SkillManager
        from tools import Tools

        self._lock = threading.Lock()
        self.event_callback = event_callback
        self.status = "初始化"
        self.last_sent_message_id = None
        self._owner = False
        self._orig_confirm = self._confirm

        cfg = AgentConfig()
        self.cfg = cfg
        self.fun_mode = _FunSwitch(cfg)
        self.memory = Memory(cfg.memory_dir, persona_name=cfg.current_personality)
        self._skill_mgr = SkillManager(getattr(cfg, "skills_dirs", ["./skills"]))
        self.tools = Tools(
            self.memory,
            confirm_callback=self._confirm,
            output_callback=lambda _s: None,
            task_scheduler=None,
            gui=None,
        )
        self._target = None
        self._dest_label = ""
        self._pending_images = []
        self._sent_image_paths = set()
        self._orig_show_image = self.tools.show_image
        self._orig_generate_image = self.tools.generate_image
        self._orig_send_to = self.tools.send_to
        self.tools.show_image = self._show_image
        self.tools.generate_image = self._generate_image
        self.tools.send_to = self._send_to
        self.agent = AIAgent(
            cfg,
            self.memory,
            self.tools,
            skill_manager=self._skill_mgr,
        )
        self.agent.output_callback = lambda _s: None
        self.agent.system_output_callback = lambda _s: None

    # ---- QQBotHandler 直接调用的接口 ----
    def set_target(self, msg_type, user_id, group_id):
        self._target = (str(msg_type or ""), str(user_id or ""), str(group_id or ""))
        if self._target[0] == "group":
            self._dest_label = f"QQ群({self._target[2]})"
        else:
            self._dest_label = f"QQ私聊({self._target[1]})"
        try:
            self.agent.output_target = self._dest_label
        except Exception:
            pass

    def set_owner(self, is_owner: bool):
        self._owner = bool(is_owner)
        try:
            self.agent.access_role = "owner" if self._owner else "guest"
        except Exception:
            pass

    def _queue_image(self, path):
        try:
            p = os.path.abspath(os.path.expanduser(str(path)))
        except Exception:
            return
        if os.path.isfile(p) and p not in self._pending_images:
            self._pending_images.append(p)

    def _show_image(self, path: str):
        result = self._orig_show_image(path)
        if str(result).startswith("SUCCESS"):
            self._queue_image(path)
        return result

    def _generate_image(self, prompt: str, size: str = None, n: int = 1, reference_images: List[str] = None):
        result = self._orig_generate_image(prompt, size=size, n=n, reference_images=reference_images)
        try:
            for line in str(result).splitlines():
                m = re.match(r"\s*-\s+(.+)$", line)
                if m:
                    self._queue_image(m.group(1).strip())
        except Exception:
            pass
        return result

    def _send_to(self, target_type: str, target_id: str, content: str):
        # 记录 AI 显式发送过的图片，避免再自动补发一次
        try:
            for m in re.finditer(r"\[IMAGE:([^\]]+)\]", str(content or "")):
                self._sent_image_paths.add(os.path.abspath(os.path.expanduser(m.group(1).strip())))
        except Exception:
            pass
        return self._orig_send_to(target_type, target_id, content)

    def _flush_images(self):
        """把本轮 AI 展示/生成的图片补发到当前 QQ 会话。"""
        if not self._target:
            return
        msg_type, user_id, group_id = self._target
        if msg_type == "group" and group_id:
            target_type, target_id = "group", group_id
        elif user_id:
            target_type, target_id = "private", user_id
        else:
            return
        for p in list(self._pending_images):
            if p in self._sent_image_paths:
                continue
            try:
                self._orig_send_to(target_type, target_id, f"[IMAGE:{p}]")
            except Exception as e:
                print(f"[QQ图片] 发送失败: {e}")

    def _confirm(self, message):
        """QQ 端没有桌面确认框：需要确认的危险操作一律拒绝，避免静默执行。"""
        print(f"[QQ] 已拦截待确认操作: {message}")
        return False

    def _run_scoped_agent(self, prompt, is_owner):
        """群聊/多人场景：所有渠道共用同一份记忆，只按权限换工具。"""
        from agent import AIAgent
        from permissions import GuestTools, GUEST_NOTICE, OWNER_NOTICE

        old_confirm = self.tools.confirm_callback
        try:
            if is_owner:
                self.tools.confirm_callback = lambda _m: True
                tools = self.tools
            else:
                tools = GuestTools(self.tools)
            agent = AIAgent(self.cfg, self.memory, tools, skill_manager=self._skill_mgr)
            agent.output_callback = self.agent.output_callback
            agent.system_output_callback = self.agent.system_output_callback
            agent.output_target = self._dest_label
            agent.access_role = "owner" if is_owner else "guest"
            agent.personality_prompt = ((agent.personality_prompt or "") + "\n\n"
                                        + (OWNER_NOTICE if is_owner else GUEST_NOTICE))
            agent.run(prompt)
        finally:
            self.tools.confirm_callback = old_confirm

    def _run_guest_agent(self, prompt):
        from agent import AIAgent
        from permissions import GuestTools, GUEST_NOTICE

        guest_tools = GuestTools(self.tools)
        guest_agent = AIAgent(self.cfg, self.memory, guest_tools,
                              skill_manager=self._skill_mgr)
        guest_agent.output_callback = self.agent.output_callback
        guest_agent.system_output_callback = self.agent.system_output_callback
        guest_agent.output_target = self._dest_label
        guest_agent.access_role = "guest"
        guest_agent.personality_prompt = ((guest_agent.personality_prompt or "")
                                         + "\n\n" + GUEST_NOTICE)
        guest_agent.run(prompt)

    def run_agent(self, prompt: str):
        # QQBotHandler 已在独立线程中调用；这里保持同步执行，
        # 让 handler 设置的 output_callback 能收到流式输出。
        with self._lock:
            self._pending_images = []
            self._sent_image_paths = set()
            try:
                group_id = ""
                if self._target and self._target[0] == "group":
                    group_id = self._target[2]
                if group_id:
                    self._run_scoped_agent(prompt, self._owner)
                elif self._owner:
                    from permissions import OWNER_NOTICE
                    old_confirm = self.tools.confirm_callback
                    self.tools.confirm_callback = lambda _m: True
                    try:
                        self.agent.run(prompt + "\n\n" + OWNER_NOTICE)
                    finally:
                        self.tools.confirm_callback = old_confirm
                else:
                    self._run_guest_agent(prompt)
            finally:
                self._flush_images()

    def _send_text_to_target(self, text):
        if not text:
            return
        if self._target:
            msg_type, user_id, group_id = self._target
            if msg_type == "group" and group_id:
                target_type, target_id = "group", group_id
            elif user_id:
                target_type, target_id = "private", user_id
            else:
                target_type = target_id = ""
            if target_type:
                try:
                    self._orig_send_to(target_type, target_id, text)
                except Exception as e:
                    print(f"[QQ热闹模式] 发送失败: {e}")
        # 无论 QQ 是否发送成功，都同步到 Web UI 事件流
        self.display_assistant_message(text)

    def run_fun_mode(self, prompt: str):
        """QQ 端热闹模式：最多 3 个人格轮流回复当前会话。"""
        if not self._owner:
            # 非主人不允许借热闹模式绕过工具白名单
            self.run_agent(prompt)
            return
        with self._lock:
            try:
                pdir = getattr(self.cfg, "personality_dir", "./AI人格")
                names = [d for d in os.listdir(pdir)
                         if os.path.isdir(os.path.join(pdir, d))] if os.path.isdir(pdir) else []
                names = names[:3] or [str(getattr(self.cfg, "current_personality", "TGAI"))]
                from wechat_onebot import _run_agent_collect
                replies = []
                for name in names:
                    reply, err = _run_agent_collect(prompt, name, is_owner=True,
                                                    destination=self._dest_label)
                    if err:
                        reply = err
                    if reply:
                        replies.append((str(name), str(reply)))
                if not replies:
                    return
                if bool(getattr(self.cfg, "fun_mode_combined", True)):
                    if len(replies) == 1:
                        text = replies[0][1]
                    else:
                        text = "\n\n".join(f"【{n}】{r}" for n, r in replies)
                    # 合并成一条，避免同一个人格账号连续刷屏
                    if len(text) > 1800:
                        text = text[:1800].rstrip() + "…"
                    self._send_text_to_target(text)
                else:
                    for _name, reply in replies:
                        self._send_text_to_target(reply)
            except Exception as e:
                print(f"[QQ热闹模式] 失败: {e}")

    def display_user_message(self, text: str, source: str = "qq"):
        print(f"[QQ用户] {text}")
        if self.event_callback:
            try:
                self.event_callback("qq_user", text)
            except Exception:
                pass

    def display_assistant_message(self, text: str, source: str = "qq"):
        # 回复本身已由 QQBotHandler 发到 QQ，这里只记录并同步到 Web UI。
        print(f"[QQ助手] {text}")
        if self.event_callback:
            try:
                self.event_callback("qq_ai", text)
            except Exception:
                pass

    def update_status(self, text: str):
        self.status = str(text)
        print(f"[QQ状态] {self.status}")

    # 兼容 QQBotHandler 里可选的 fun_mode 检查
    # （未提供 fun_mode 属性时，handler 会走普通 run_agent）
