"""
TG 智能眼镜 —— 客户端模型的薄封装。

眼镜和手机端一样，是 TGH 的服务端 5001 的**客户端**：
它发心跳登记自己、来取队列、确认已处理。

因此这个文件不再包含： UDP 8889 发现、眼镜侧 WebSocket 服务、PC 主动拨号连接。
那些都属于旧的「眼镜当服务器」设计，已删除。真正的会话与队列放在
``ai_hardware.glasses_registry``，HTTP 接口在 ``api_server.py`` 的 ``/api/glasses/*``。

这里保留 TGSmartGlasses 这个名字，是为了让 GUI 和工具里的旧调用不必立刻改；
它现在只是寄存器的一层视图。
"""
from __future__ import annotations

from typing import Any, Dict, List, Optional

from .glasses_registry import REGISTRY


class TGSmartGlasses:
    """一台眼镜的只读视图 + 发送入口。"""

    def __init__(self, name: str = ""):
        self.name = (name or "").strip()
        self.on_connected = None
        self.on_disconnected = None
        self.on_voice_data = None          # 语音在眼镜本地走 AI 助手，TGH 不接收音频
        self.on_camera_frame = None        # 照片留在眼镜的存储卡上，TGH 不接收画面
        self.on_notification = None

    # ------------------------------------------------------------------ 状态
    @property
    def session(self):
        return REGISTRY.get(self.name) if self.name else REGISTRY.first_online()

    @property
    def connected(self) -> bool:
        sess = self.session
        return bool(sess and sess.online)

    @property
    def device_ip(self) -> str:
        sess = self.session
        return sess.ip if sess else ""

    @property
    def battery_level(self) -> Optional[int]:
        sess = self.session
        return sess.battery if sess else None

    def status(self) -> Dict[str, Any]:
        sess = self.session
        return sess.snapshot() if sess else {"online": False}

    # ------------------------------------------------------------------ 动作
    def connect(self, ip: str = None) -> bool:      # noqa: ARG002 - 接口保持兼容
        """眼镜自己连上来，这边只报告是否已有在线会话。"""
        return self.connected

    def disconnect(self) -> None:
        """PC 不能替眼镜断线；这里只清空本地视图。"""
        return None

    def send_text(self, text: str) -> bool:
        return REGISTRY.say(str(text), self.name)

    def send_notification(self, title: str, body: str = "") -> bool:
        return REGISTRY.notify(str(title), str(body), self.name)

    def command(self, cmd: str, **args: Any) -> bool:
        return REGISTRY.command(cmd, dict(args), self.name)

    # ------------------------------------------------------------------ 队列
    def pending(self, since: int = 0, limit: int = 8) -> List[Dict[str, Any]]:
        sess = self.session
        return sess.drain(since=since, limit=limit) if sess else []

    def ack(self, up_to: int) -> int:
        sess = self.session
        return sess.ack(up_to) if sess else 0
