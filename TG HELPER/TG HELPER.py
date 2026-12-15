# -*- coding: utf-8 -*-
"""
TG HELPER 启动器（Web 版，唯一入口）
====================================
双击本文件启动：
1. 检查 Python / pip 环境
2. 安装服务必需的核心依赖（flask / requests / pywebview，控制台进度）
3. 启动本地 Web 服务（端口 5002）并打开 pywebview 窗口
4. 首次启动：WebUI 引导页完成「依赖检查安装 + 配置向导」，配置完直接进主界面（无需重启）

依赖策略：
- 核心依赖（保证 Web 服务能启动）由本启动器安装
- 其余重依赖（REQUIRED_PACKAGES）由 WebUI 引导页按需一键安装（显示进度）
"""
import os
import sys
import subprocess

BASE_DIR = os.path.dirname(os.path.abspath(__file__))

# 服务必需的核心依赖（缺了 Web 界面起不来，必须先装）
CORE_PACKAGES = ["flask", "requests", "pywebview"]

# 单实例互斥句柄（Windows 命名互斥体；必须保持到进程结束，不能释放/被 GC）
_SINGLE_INSTANCE_HANDLE = None


def acquire_single_instance():
    """Windows 下单实例保护：重复启动 TGH 时直接退出，避免两个后端同时抢端口/抢 QQ 机器人。
    返回 True=本进程是唯一实例；False=已有实例在运行。非 Windows 或失败时放行（不阻塞启动）。"""
    global _SINGLE_INSTANCE_HANDLE
    if os.name != "nt":
        return True
    try:
        import ctypes
        kernel32 = ctypes.windll.kernel32
        handle = kernel32.CreateMutexW(None, False, "Local\\TGHELPER_SINGLE_INSTANCE_V1")
        if not handle:
            return True
        ERROR_ALREADY_EXISTS = 183
        if kernel32.GetLastError() == ERROR_ALREADY_EXISTS:
            try:
                kernel32.CloseHandle(handle)
            except Exception:
                pass
            return False
        _SINGLE_INSTANCE_HANDLE = handle
        return True
    except Exception:
        return True


def get_python_executable():
    if getattr(sys, 'frozen', False):
        return sys.executable
    return sys.executable


def check_python_environment():
    python_exe = get_python_executable()
    try:
        subprocess.run([python_exe, "-m", "pip", "--version"],
                       capture_output=True, check=True, timeout=30)
        return True
    except Exception:
        return False


def get_installed_packages():
    python_exe = get_python_executable()
    try:
        result = subprocess.run(
            [python_exe, "-m", "pip", "list", "--format=freeze"],
            capture_output=True, text=True, timeout=60
        )
        installed = set()
        for line in result.stdout.splitlines():
            name = line.split("==")[0].strip().lower()
            if name:
                installed.add(name)
        return installed
    except Exception:
        return set()


def _pip_install(pkg, log_callback=None):
    python_exe = get_python_executable()
    sources = [
        "",  # 默认源
        "-i https://pypi.tuna.tsinghua.edu.cn/simple",
        "-i https://mirrors.aliyun.com/pypi/simple/",
    ]
    for src in sources:
        cmd = [python_exe, "-m", "pip", "install", pkg]
        if src:
            cmd += src.split()
        cmd += ["--quiet", "--disable-pip-version-check", "--no-input"]
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
            if r.returncode == 0:
                return True
        except Exception:
            continue
    return False


def ensure_core_packages(log_callback=None):
    """安装服务必需的核心依赖（flask/requests/pywebview）"""
    installed = get_installed_packages()
    for pkg in CORE_PACKAGES:
        if pkg.lower() in installed:
            if log_callback:
                log_callback(f"✅ {pkg} 已安装")
            continue
        if log_callback:
            log_callback(f"正在安装核心依赖 {pkg} ...")
        if not _pip_install(pkg, log_callback):
            if log_callback:
                log_callback(f"❌ 安装 {pkg} 失败，请手动执行: pip install {pkg}")
            return False
        if log_callback:
            log_callback(f"✅ {pkg} 安装完成")
    return True


def main():
    print("=" * 50)
    print("  TG HELPER 启动器 (Web)")
    print("=" * 50)

    if not acquire_single_instance():
        print("ℹ️ TG HELPER 已在运行，本次不重复启动（避免双实例抢 QQ 机器人/端口）。")
        print("   TGH 界面：http://127.0.0.1:5002")
        if os.environ.get("TGH_NO_BROWSER") != "1":
            try:
                import webbrowser
                webbrowser.open("http://127.0.0.1:5002")
            except Exception:
                pass
        return

    if not check_python_environment():
        print("❌ Python 环境不完整（pip 不可用）。请安装 Python 并勾选 'Add Python to PATH'。")
        print("   下载地址: https://www.python.org/downloads/")
        input("按回车退出...")
        sys.exit(1)
    print("✅ Python 环境正常")

    # 安装核心依赖（保证 Web 服务能启动）
    print("正在检查核心依赖...")
    ensure_core_packages(log_callback=lambda m: print(" ", m))

    # 启动 Web 服务 + 界面
    sys.path.insert(0, BASE_DIR)
    try:
        import web_api_server
    except Exception as e:
        print(f"❌ 加载 Web 服务失败: {e}")
        input("按回车退出...")
        sys.exit(1)

    print("\n正在启动 TG HELPER Web 界面...")
    web_api_server.launch_web_ui("127.0.0.1", 5002)


if __name__ == "__main__":
    main()
