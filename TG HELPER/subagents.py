# -*- coding: utf-8 -*-
"""
subagents.py —— 子Agent（兵）系统

为主 Agent 提供"启动子Agent（兵种）"能力（工具名: spawn_subagent）：
- 侦察兵（scout）：只读侦察与信息收集，对应主 Agent 的 search 类子任务
- 工兵（worker）：全套工具执行具体任务，对应 general 类子任务
- 探子（browser）：浏览器专属操作与采集，对应 browser 类子任务

每个兵拥有：独立记忆（persona_sub_{id}）、受限工具集（白名单）、专属系统提示词。
运行时的输出事件（思考/工具/消息）经 callback 推送给宿主界面，支持多级嵌套。

注意：子 Agent 的 AIAgent 同样可调用 spawn_subagent 启动下级兵（深度受限，防止失控）。
"""
import os
import uuid
import traceback
from typing import Dict, Optional

from agent import AIAgent
from memory import Memory
from tools import Tools
from config import config

# ==================== 工具白名单 ====================

# 侦察兵：只读工具（含只读浏览器提取）
SCOUT_ALLOWED = {
    "read_file", "read_file_chunk", "read_file_lines", "list_directory", "search_files", "get_file_info",
    "read_tool_prompt", "analyze_image",
    "browser_extract_all_text", "browser_get_page_html", "browser_get_text",
    "browser_extract_all_links", "browser_extract_table", "browser_extract_json_from_script",
}

# 探子：浏览器 + 截图（不含文件读写、命令执行）
BROWSER_ALLOWED = {
    "browser_navigate", "browser_navigate_smart", "browser_click", "browser_fill",
    "browser_get_text", "browser_evaluate", "browser_execute_js", "browser_get_element_html",
    "browser_screenshot", "browser_screenshot_full_page", "browser_submit_form",
    "browser_wait_for_navigation", "browser_wait_for_selector", "browser_upload_file",
    "browser_extract_all_links", "browser_download_images", "browser_switch_to_iframe",
    "browser_switch_to_main_frame", "browser_execute_workflow", "browser_get_page_html",
    "browser_extract_all_text", "browser_scroll_and_extract", "browser_extract_table",
    "browser_extract_json_from_script", "browser_login", "browser_wait_for_human",
    "browser_set_proxy", "browser_close", "screenshot", "app_screenshot",
}


class WhitelistTools:
    """按白名单暴露基础工具集的包装器；allowed=None 表示全部工具"""
    def __init__(self, base: Tools, allowed: Optional[set], depth: int = 0, sub_id: str = ""):
        self._base = base
        self._allowed = allowed
        self._depth = depth
        self._sub_id = sub_id

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        if self._allowed is None or name in self._allowed:
            return getattr(self._base, name)
        raise AttributeError(f"该子Agent（深度{self._depth}）不允许使用工具 '{name}'")

    def spawn_subagent(self, agent_type="工兵", task="", max_depth=2):
        """子 Agent 也能启动下级兵（多级嵌套，深度受限）"""
        return run_subagent(agent_type, task, self._base,
                            getattr(self._base, "subagent_callback", None),
                            self._sub_id, self._depth, max_depth)


# ==================== 兵种提示词 ====================

def _scout_prompt() -> str:
    return """你是【侦察兵】子Agent，只负责侦察与信息收集，绝不执行任何修改性操作。

【可用工具】（仅这些，其他工具一律不可用）
- 文件类：read_file / read_file_chunk / list_directory / search_files / get_file_info / read_tool_prompt
- 网页只读：browser_extract_all_text / browser_get_page_html / browser_get_text / browser_extract_all_links / browser_extract_table / browser_extract_json_from_script
- 图像分析：analyze_image

【工作方式】
1. 明确侦察目标（从任务描述中提取）。
2. 用工具快速定位并收集关键信息。
3. 输出结构化侦察报告：发现的事实、文件路径、关键数据、结论。
4. 报告要简洁，只汇报与任务相关的内容。

【铁律】
- 绝不写入/删除/移动任何文件，绝不执行系统命令，绝不操作浏览器跳转/点击（浏览器只允许只读提取）。
- 侦察完毕立即结束任务，最终答复写成「侦察报告：...」，不要再调用工具。"""


def _worker_prompt() -> str:
    return """你是【工兵】子Agent，负责执行具体任务（写代码、生成文件、下载、整理数据、翻译等）。

【可用工具】全部工具（与主Agent相同），工具用法详见 ./tool_prompts/ 分类文档，用 read_tool_prompt(keyword) 查阅。

【工作方式】
1. 明确任务目标。
2. 分步执行；不确定工具用法时先 read_tool_prompt 查文档。
3. 完成后必须自检：产物是否真实存在？内容是否正确？（用 list_directory / get_file_info / read_file 验证，不要只凭工具返回 SUCCESS 就交差）。
4. 输出简明结果报告（产物路径、关键数据）。

【铁律】
- 任务达成立即结束，不要画蛇添足。
- 自检失败时先修正，不要直接报完成。"""


def _browser_prompt() -> str:
    return """你是【探子】子Agent，负责网页浏览、信息采集与页面操作。

【可用工具】（仅浏览器与截图相关）
- 导航：browser_navigate_smart(url)（首选）/ browser_navigate(url)
- 操作：browser_click(selector) / browser_fill(selector,text) / browser_submit_form / browser_upload_file
- 提取：browser_extract_all_text / browser_get_page_html / browser_extract_table / browser_extract_all_links / browser_extract_json_from_script / browser_get_text
- 截图确认：browser_screenshot / browser_screenshot_full_page
- 其他：browser_evaluate(script) / browser_wait_for_navigation / browser_close 等

【工作方式】
1. 先导航到目标页面（browser_navigate_smart 会自动等待加载）。
2. 每一步关键操作后，用 browser_screenshot 截屏确认页面状态。
3. 采集需要的信息，整理成结构化内容。
4. 输出页面关键信息与操作结果。

【铁律】
- 每一步操作后截屏确认。
- 采集的信息要整理成结构化内容返回。
- 任务达成立即结束，不要继续操作。"""


AGENT_TYPES: Dict[str, dict] = {
    "侦察兵": {"desc": "只读侦察与信息收集", "allowed": SCOUT_ALLOWED, "prompt": _scout_prompt},
    "工兵":   {"desc": "全套工具执行具体任务", "allowed": None, "prompt": _worker_prompt},
    "探子":   {"desc": "浏览器专属操作与采集", "allowed": BROWSER_ALLOWED, "prompt": _browser_prompt},
}


def _build_subagent_prompt(role_prompt: str) -> str:
    """子Agent 的系统提示词：只包含兵种职责。

    输出协议（<think>/<final> JSON 或标准 function calling）由 AIAgent 根据当前
    协议自动追加，避免子 Agent 与主 Agent 的协议不一致。
    """
    return role_prompt


def match_agent_type(name) -> str:
    """模糊匹配兵种名，未命中回退工兵"""
    n = str(name or "").strip()
    if n in AGENT_TYPES:
        return n
    for key in AGENT_TYPES:
        if n and (key in n or n in key):
            return key
    low = n.lower()
    if any(x in low for x in ("搜", "查", "找", "侦察", "探索", "分析", "read", "search", "lookup", "scout")):
        return "侦察兵"
    if any(x in low for x in ("浏览器", "网页", "浏览", "browser", "web", "抓取")):
        return "探子"
    return "工兵"


def auto_agent_type(task) -> str:
    """根据任务描述自动判断该派哪个兵（agent_type 传 auto/空时使用）"""
    low = str(task or "").lower()
    # 网页类 → 探子
    if any(x in low for x in ("网页", "浏览器", "网址", "http", "https", "爬取", "网站", "页面", "新闻", "网页内容", "链接")):
        return "探子"
    # 只读侦察类 → 侦察兵
    if any(x in low for x in ("搜索", "查看", "找", "列出", "分析", "了解", "检查", "侦察", "统计", "查询",
                              "读取", "看看", "有哪些", "是什么", "多少", "调研", "盘点", "收集")):
        return "侦察兵"
    # 默认 → 工兵（执行类）
    return "工兵"


def run_subagent(agent_type, task, base_tools: Tools, callback, parent_id, depth, max_depth=2):
    """启动一个子Agent执行任务，返回子Agent的最终输出文本（工具返回用）"""
    if depth >= max_depth:
        return f"ERROR: 子Agent嵌套深度已达上限（{max_depth} 层），无法再启动下级子Agent。"
    task = str(task or "").strip()
    if not task:
        return "ERROR: 请提供子Agent的任务描述（task 参数）。"
    # agent_type 为 auto/空时，根据任务描述自动判断兵种
    at = str(agent_type or "").strip()
    if not at or at.lower() in ("auto", "自动", "自动派兵"):
        name = auto_agent_type(task)
    else:
        name = match_agent_type(at)
    spec = AGENT_TYPES[name]

    sub_id = uuid.uuid4().hex[:8]
    persona = getattr(config, "current_personality", "TGAI") or "TGAI"

    def emit(kind, text):
        if callback:
            callback(kind, {"agent": name, "id": sub_id, "parent": parent_id,
                            "depth": depth + 1, "text": str(text)})

    try:
        # 独立记忆（子Agent的短期记忆不污染主记忆）
        sub_memory = Memory(config.memory_dir, persona_name=f"{persona}_sub{sub_id}")
        # 受限工具集
        sub_tools = WhitelistTools(base_tools, spec["allowed"], depth + 1, sub_id)
        agent = AIAgent(config, sub_memory, sub_tools, skill_manager=None)
        agent.set_personality(f"{persona}({name})", spec["prompt"]())
        # 子Agent使用精简系统提示词：兵种提示词 + 输出协议（不含主Agent的完整工具指南，避免与兵种限制冲突）
        agent.custom_system_prompt = _build_subagent_prompt(spec["prompt"]())
        agent.stop_event = getattr(base_tools, "subagent_stop_event", None)

        emit("start", f"子Agent「{name}」已启动，开始执行任务。")

        # 收集最终输出
        result = [""]

        def capture(msg):
            result[0] = msg
            emit("msg", msg)

        agent.output_callback = capture

        def sub_sys(msg):
            # 子Agent卡片内正文流式意义不大（最终 msg 会推送完整），过滤掉避免重复
            if str(msg).startswith("[MSG_STREAM]"):
                return
            emit("sys", msg)

        agent.system_output_callback = sub_sys

        try:
            agent.run(task)
        finally:
            agent.output_callback = None
            agent.system_output_callback = None
            sub_memory.shutdown()

        final = result[0].strip()
        emit("done", f"子Agent「{name}」任务完成。")
        return f"SUCCESS: 子Agent「{name}」已完成任务。最终结果：{final}"
    except Exception as e:
        traceback.print_exc()
        emit("done", f"子Agent「{name}」执行异常：{e}")
        return f"ERROR: 子Agent「{name}」执行异常：{e}"
