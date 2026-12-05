"""
眼镜会话登记与下行队列。

设计前提（来自用户）：眼镜和手机端一样，是 TGH 的**客户端**。
因此 TGH 不能主动拨号给眼镜，只能：

  * 接收眼镜的心跳，按最后心跳时间判断"在线"；
  * 把要下发的文本/指令放进该眼镜的队列，等它自己来取。

这样 PC 端不需要监听额外端口、不需要 UDP 发现，也不需要眼镜开 WebSocket 服务。
"""
from __future__ import annotations

import threading
import time
import itertools
from typing import Any, Dict, List, Optional

# 心跳超过这个秒数就算离线。眼镜端约每 5 秒一次，留三倍余量。
ONLINE_TIMEOUT_S = 20.0
# 队列上限：眼镜离线时不能让内存无限增长。
MAX_PENDING = 32


class GlassesSession:
    """一台眼镜的全部状态。"""

    def __init__(self, name: str, kind: str = "glasses") -> None:
        self.name = name
        self.kind = kind
        self.first_seen = time.time()
        self.last_seen = time.time()
        # 只有收到过心跳才算"见过的设备"。仅因为要发消息而临时建出来的会话必须算离线，
        # 否则名字打错一次就让系统以为眼镜在线。
        self.confirmed = False
        self.battery: Optional[int] = None
        self.page: str = ""
        self.app: str = ""
        self.ip: str = ""
        self.firmware: str = ""
        self._pending: List[Dict[str, Any]] = []
        self._next_id = itertools.count(1)
        self._delivered_up_to = 0          # 眼镜已确认的最大消息号

    # ------------------------------------------------------------------ state
    def touch(self, *, battery=None, page=None, app=None, ip=None,
              firmware=None) -> None:
        self.last_seen = time.time()
        self.confirmed = True
        if battery is not None:
            self.battery = int(battery)
        if page is not None:
            self.page = str(page)
        if app is not None:
            self.app = str(app)
        if ip is not None and ip:
            self.ip = str(ip)
        if firmware is not None:
            self.firmware = str(firmware)

    @property
    def online(self) -> bool:
        if not self.confirmed:
            return False
        return (time.time() - self.last_seen) <= ONLINE_TIMEOUT_S

    def snapshot(self) -> Dict[str, Any]:
        return {
            "name": self.name,
            "kind": self.kind,
            "online": self.online,
            "last_seen": round(self.last_seen, 3),
            "idle_s": round(time.time() - self.last_seen, 1),
            "battery": self.battery,
            "page": self.page,
            "app": self.app,
            "ip": self.ip,
            "firmware": self.firmware,
            "pending": len(self._pending),
            "delivered_up_to": self._delivered_up_to,
        }

    # ------------------------------------------------------------------ queue
    def push(self, kind: str, payload: Any) -> int:
        """排一条下行消息，返回消息号。"""
        msg_id = next(self._next_id)
        self._pending.append({
            "id": msg_id,
            "kind": kind,
            "payload": payload,
            "created": round(time.time(), 3),
        })
        while len(self._pending) > MAX_PENDING:
            self._pending.pop(0)
        return msg_id

    def drain(self, since: int = 0, limit: int = 8) -> List[Dict[str, Any]]:
        """取出尚未确认的消息。眼镜用 since=已确认号 来避免重复。"""
        out = []
        for item in self._pending:
            if item["id"] <= since:
                continue
            out.append(dict(item))
            if len(out) >= limit:
                break
        return out

    def ack(self, up_to: int) -> int:
        """确认已处理到某条；之前的消息从队列里删掉。"""
        if up_to <= 0:
            return len(self._pending)
        before = len(self._pending)
        self._pending = [m for m in self._pending if m["id"] > up_to]
        if up_to > self._delivered_up_to:
            self._delivered_up_to = up_to
        return before - len(self._pending)


class GlassesRegistry:
    """所有眼镜会话的寄存器。线程安全：Flask 的多线程会同时进来。"""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._sessions: Dict[str, GlassesSession] = {}

    # ------------------------------------------------------------------ lookup
    def session(self, name: str, *, create: bool = True,
                kind: str = "glasses") -> Optional[GlassesSession]:
        name = (name or "").strip() or "tg-glasses"
        with self._lock:
            sess = self._sessions.get(name)
            if sess is None and create:
                sess = GlassesSession(name, kind)
                self._sessions[name] = sess
            return sess

    def get(self, name: str) -> Optional[GlassesSession]:
        with self._lock:
            return self._sessions.get(name)

    def first_online(self) -> Optional[GlassesSession]:
        with self._lock:
            for sess in self._sessions.values():
                if sess.online:
                    return sess
        return None

    def all(self) -> List[Dict[str, Any]]:
        with self._lock:
            return [s.snapshot() for s in self._sessions.values()]

    def any_online(self) -> bool:
        return self.first_online() is not None

    # ------------------------------------------------------------------ actions
    def enqueue(self, kind: str, payload: Any, name: str = "") -> Optional[int]:
        """给指定眼镜（默认给第一台在线的）排一条消息。

        只投给**在线**的眼镜：离线时排进去的语音会在它下次上线时突然冒出来，那比丢失更糟。
        队列本身仍然存在，用于已经在线、还没来得及取走的那几条。
        """
        sess = self.session(name) if name else self.first_online()
        if sess is None or not sess.online:
            return None
        return sess.push(kind, payload)

    def say(self, text: str, name: str = "") -> bool:
        """让眼镜说话：入队一条 speak。"""
        return self.enqueue("speak", {"text": text}, name) is not None

    def notify(self, title: str, body: str, name: str = "") -> bool:
        return self.enqueue("notify", {"title": title, "body": body}, name) is not None

    def command(self, cmd: str, args: Optional[Dict[str, Any]] = None,
                name: str = "") -> bool:
        """让眼镜做事：open_app / take_photo / set_volume ..."""
        return self.enqueue("command", {"cmd": cmd, "args": args or {}}, name) is not None


REGISTRY = GlassesRegistry()
