# -*- coding: utf-8 -*-
"""
config_manager.py —— 配置读写（无 GUI 依赖）

首次启动引导已迁移到 WebUI（web_api_server + web_ui），
本模块只负责配置文件的读写，不再弹 PyQt 向导。

被引用处：
- config.py: from config_manager import load_config, CONFIG_FILE
- web_api_server.py: from config_manager import CONFIG_FILE, load_config
"""
import os
import json
import threading

CONFIG_FILE = os.path.expanduser("~/.agent_config.json")
_LOCK_FILE = os.path.expanduser("~/.agent_config.lock")
_RLOCK = threading.RLock()


class _FileLock:
    """跨进程文件锁（Windows msvcrt / POSIX fcntl），避免两个 TG HELPER 同时写配置。"""
    def __init__(self, path):
        self.path = path
        self.fh = None

    def __enter__(self):
        self.fh = open(self.path, "a+")
        try:
            import msvcrt
            self.fh.seek(0)
            msvcrt.locking(self.fh.fileno(), msvcrt.LK_LOCK, 1)
        except Exception:
            try:
                import fcntl
                fcntl.flock(self.fh.fileno(), fcntl.LOCK_EX)
            except Exception:
                pass
        return self

    def __exit__(self, *a):
        try:
            import msvcrt
            self.fh.seek(0)
            msvcrt.locking(self.fh.fileno(), msvcrt.LK_UNLCK, 1)
        except Exception:
            pass
        try:
            self.fh.close()
        except Exception:
            pass
        try:
            _RLOCK.release()
        except Exception:
            pass


def _config_lock():
    _RLOCK.acquire()
    return _FileLock(_LOCK_FILE)


def load_config():
    """加载配置（文件不存在或损坏返回空 dict，不弹窗）"""
    if os.path.exists(CONFIG_FILE):
        try:
            with open(CONFIG_FILE, 'r', encoding='utf-8') as f:
                return json.load(f)
        except Exception:
            pass
    return {}


def save_config(cfg):
    """原子保存配置到 CONFIG_FILE（先写临时文件再替换，损坏半成品不会覆盖原文件）。"""
    try:
        tmp = CONFIG_FILE + ".tmp"
        with open(tmp, 'w', encoding='utf-8') as f:
            json.dump(cfg, f, indent=2, ensure_ascii=False)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, CONFIG_FILE)
        return True
    except Exception:
        return False


def is_configured():
    """是否已完成首启配置（有 API Key / Base URL / 本地模型 任一即视为已配置）"""
    cfg = load_config()
    return bool(cfg.get("ai_api_key") or cfg.get("ai_base_url") or cfg.get("local_model"))


def load_config_strict():
    """读取配置；文件损坏时抛异常而不是返回空 dict（防止把整份配置覆盖成几个字段）。"""
    if not os.path.exists(CONFIG_FILE):
        return {}
    with open(CONFIG_FILE, 'r', encoding='utf-8') as f:
        data = json.load(f)
    if not isinstance(data, dict):
        raise ValueError("config is not a JSON object")
    return data


def update_config(partial: dict):
    """合并更新配置字段（保留已有字段）；跨进程加锁，损坏时绝不覆盖。"""
    with _config_lock():
        try:
            cfg = load_config_strict()
        except Exception:
            cfg = {}   # 损坏时只允许写回 partial，但不再清空其他字段的调用都会走 load 失败分支
            raise
        cfg.update(partial or {})
        save_config(cfg)
        return cfg
