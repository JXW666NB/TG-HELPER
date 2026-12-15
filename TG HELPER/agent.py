import json
import requests
import re
import os
import time
import inspect
from typing import List, Dict

# ========== 本地模型支持 ==========
from local_llm import LocalLLM
from local_model_manager import LocalModelManager
# ===============================

# ==================== 原生工具调用（OpenAI function calling） ====================
from tool_schema import PARALLEL_SAFE_TOOLS, build_tool_schemas, validate_tool_schemas


class _NativeToolsUnsupported(Exception):
    """端点明确不支持 tools/tool_calls 时抛出，用于触发 JSON 协议自动回退"""


# 已确认不支持原生工具调用的端点：{(base_url, model)}，仅进程内生效
_NATIVE_UNSUPPORTED = set()

# todo_write 是 Agent 内置的虚拟工具（不落在 Tools 实例上），用于原生协议维护任务清单
TODO_WRITE_SCHEMA = {
    "type": "function",
    "function": {
        "name": "todo_write",
        "description": "更新任务清单（全量替换）。仅规划型/多步任务使用；列出清单后必须实际执行各项，"
                       "全部完成后把对应项 status 改为 done。",
        "parameters": {
            "type": "object",
            "properties": {
                "items": {
                    "type": "array",
                    "description": "最新全量清单（不是增量）",
                    "items": {
                        "type": "object",
                        "properties": {
                            "content": {"type": "string", "description": "步骤描述"},
                            "status": {"type": "string", "enum": ["pending", "done"],
                                       "description": "pending=未完成，done=已完成"},
                        },
                        "required": ["content", "status"],
                    },
                }
            },
            "required": ["items"],
        },
    },
}
# ================================================================================


# ==================== 流式正文提取（打字机效果，移植自 TG_HELPER_MOBILE） ====================

def _extract_stream_think_final(text: str):
    """流式解析：<think>/<final> 标签未闭合时也提取（用于打字机效果）"""
    think = ""
    final_content = ""
    think_open = text.find("<think>")
    if think_open >= 0:
        start = think_open + len("<think>")
        think_close = text.find("</think>", start)
        think = text[start:think_close if think_close > think_open else None].strip()
    final_open = text.find("<final>")
    if final_open >= 0:
        final_content = text[final_open + len("<final>"):]
    return think, final_content


def _decode_json_string(s: str) -> str:
    """JSON 字符串解码（与 jsonDecode 语义一致），未闭合时也能解码"""
    def _rep(m):
        c = m.group(1)
        return {"n": "\n", "r": "\r", "t": "\t", '"': '"', "\\": "\\", "/": "/"}.get(c, m.group(0))
    return re.sub(r"\\(.)", _rep, s)


def _extract_stream_message(final_content: str) -> str:
    """流式提取 <final> JSON 里的 message 字段（未闭合时返回可用的前缀）"""
    if not final_content:
        return ""
    closed = re.search(r'"message"\s*:\s*"((?:[^"\\]|\\.)*)"', final_content)
    if closed:
        return _decode_json_string(closed.group(1))
    pre = re.search(r'"message"\s*:\s*"', final_content)
    if pre:
        raw = final_content[pre.end():]
        # 截断到 JSON 结构分隔符（", 或 "}），避免混入后续字段碎片
        cut_comma = raw.find('",')
        cut_brace = raw.find('"}')
        cut = cut_comma if cut_comma >= 0 else cut_brace
        if cut >= 0:
            raw = raw[:cut]
        # 丢弃末尾孤 \（流式 chunk 可能切在转义序列中间）
        while raw.endswith("\\"):
            raw = raw[:-1]
        return _decode_json_string(raw)
    return ""


class AIAgent:
    def __init__(self, config, memory, tools, skill_manager=None):
        self.config = config
        self.memory = memory
        self.tools = tools
        self.skill_manager = skill_manager
        self.output_callback = print
        self.system_output_callback = print          # 系统消息输出回调（灰色提示）
        self.personality_prompt = self._load_personality_prompt()
        self.personality_name = getattr(self.config, 'current_personality', 'TGAI')
        # 渠道元数据：让 AI/记忆知道这句话来自哪里、回复要发到哪里
        self.input_source = ""       # 例如 本地聊天框 / QQ群 / 微信私聊
        self.output_target = ""      # 例如 本地聊天框 / QQ群(123) / 微信群(name)
        self.access_role = "local"   # local / owner / guest

        # 本地模型相关
        self.local_llm = None
        self.local_model_manager = LocalModelManager()
        self.custom_system_prompt = None   # 用于外部覆写系统提示词
        self.custom_protocol = None        # None=自动追加协议说明；""=不追加；字符串=追加自定义说明
        self.memory.set_ai_summarize_callback(self._summarize_callback)

        # 本轮任务使用统计（token / 缓存命中 / 费用），run() 开始时重置
        self._usage_stats = {
            "calls": 0,                 # LLM 调用次数
            "prompt_tokens": 0,         # 输入 token（含缓存命中）
            "completion_tokens": 0,     # 输出 token
            "cache_hit_tokens": 0,      # 缓存命中 token
            "total_tokens": 0,          # 总 token
        }
        self._todo_list = []            # 本轮任务清单 [{"content": "...", "status": "pending"|"done"}]
        self._plan_mode = False         # /plan 计划模式：只输出计划，不执行工具
        # 工具调用协议（json=旧 <final> 协议 / native=标准 function calling）
        self._protocol = "json"
        self._native_tools_cache = None   # 原生协议的工具 schema（每个 Agent 实例构建一次）
        self._native_tool_names = set()   # 可调用工具名集合（含 todo_write）
        self._native_no_stream_options = False  # 端点拒绝 include_usage 后置位，后续调用不再携带

    def _summarize_callback(self, lines):
        text = ''.join(lines)
        if len(text) > 4000:
            text = text[:4000] + "..."
        prompt = f"请将以下对话内容总结为一段简短的摘要（50字以内）：\n{text}"
        messages = [{"role": "user", "content": prompt}]
        try:
            response = self.call_llm(messages)
            return response.strip()
        except Exception as e:
            print(f"[Memory] 生成摘要失败: {e}")
            return ""

    def set_personality(self, name, prompt):
        self.personality_name = name
        self.personality_prompt = prompt

    def _load_personality_prompt(self):
        personality_name = getattr(self.config, 'current_personality', 'TGAI')
        personality_dir = getattr(self.config, 'personality_dir', './AI人格')
        prompt_file = os.path.join(personality_dir, personality_name, '人格提示词.txt')
        if os.path.exists(prompt_file):
            try:
                with open(prompt_file, 'r', encoding='utf-8') as f:
                    return f.read().strip()
            except:
                pass
        return ""

    def _init_local_model(self):
        local_model_name = getattr(self.config, 'local_model', '')
        if not local_model_name:
            print("[AIAgent] 未配置本地模型")
            self.local_llm = None
            return False
        print(f"[AIAgent] 尝试加载本地模型: {local_model_name}")
        if self.local_llm is not None:
            print("[AIAgent] 清理旧的本地模型实例")
            self.local_llm = None
        if not local_model_name.endswith('.gguf'):
            try:
                self.local_llm = LocalLLM(local_model_name)
                print(f"[AIAgent] ✅ Ollama 模型已加载: {local_model_name}")
                return True
            except Exception as e:
                print(f"[AIAgent] ❌ 加载 Ollama 模型失败: {e}")
                self.local_llm = None
                return False
        else:
            model_path = self.local_model_manager.get_model_path(local_model_name)
            if model_path and os.path.exists(model_path):
                try:
                    self.local_llm = LocalLLM(model_path)
                    print(f"[AIAgent] ✅ 本地 GGUF 模型已加载: {local_model_name}")
                    return True
                except Exception as e:
                    print(f"[AIAgent] ❌ 加载本地模型失败: {e}")
                    self.local_llm = None
                    return False
            else:
                print(f"[AIAgent] ⚠️ 找不到模型文件: {model_path}")
                self.local_llm = None
                return False

    def _build_system_prompt(self):
        if self.custom_system_prompt is not None:
            # 子 Agent / Planner：自定义提示词 + 当前协议说明
            # custom_protocol 为 None 时自动追加；为 "" 时不追加（提示词自带输出契约）
            if self.custom_protocol is not None:
                extra = ("\n\n" + self.custom_protocol) if self.custom_protocol else ""
                return self.custom_system_prompt + extra
            protocol = (self._native_protocol_text() if self._protocol == "native"
                        else self._json_protocol_compact())
            return self.custom_system_prompt + "\n\n" + protocol
        base_identity = "你是一个全能AI助手，名为TGAI，是用户的私人助手，不是任何其他公司的产品（如Claude、ChatGPT等）。"
        if self.personality_prompt:
            system_head = self.personality_prompt
        else:
            system_head = base_identity
        try:
            from permissions import IRON_RULE, channel_status_text
            system_head += "\n\n" + IRON_RULE
            _channel = channel_status_text(include_owner_ids=self.access_role in ("local", "owner"))
            if _channel:
                system_head += "\n\n" + _channel
        except Exception:
            pass
        if self.output_target:
            system_head += f"\n\n【本次回复将发往】{self.output_target}"
        if self.access_role in ("local", "owner"):
            _addr = str(getattr(self.config, "owner_address", "") or "").strip()
            if _addr:
                system_head += (f"\n\n【主人称呼】主人希望你称呼他为「{_addr}」；"
                                f"对主人说话时使用这个称呼，对访客不要使用。")
        if self._protocol == "native":
            return system_head + "\n\n" + self._native_protocol_text()

        tools_guide = """
【思考模式 - 必须严格遵守】
1. 每次回复前，先在 <think>...</think> 标签中写出你的思考过程：
   - 用户想要什么？原始目标是什么？
   - 我需要调用什么工具？参数怎么填？
   - 上一步工具返回的结果说明了什么？
   - 下一步该做什么？是否在推进原始目标？
2. <think> 中的内容用户看不到，你可以自由分析、推理、纠错。
3. 思考完成后，在 <final>...</final> 标签中输出最终内容。
4. 绝对禁止在 <final> 之外输出任何分析、解释、废话。
5. <final> 标签内部必须是纯 JSON 对象（不含代码块标记）。
6. **思考必须精简**：<think> 只写推理要点（目标、下一步、关键判断），每轮控制在几百字以内。不要长篇大论、不要重复已有信息。
7. **思考内禁止写代码/长内容**：绝对不要在 <think> 里输出完整代码、函数实现、文档、JSON 草稿等长内容！需要生成的文件内容直接用 write_file 写入文件，思考里最多写"将编写 xx 模块，约 N 行"这类要点。思考里的长代码既浪费 token 又拖慢响应。
8. **想完就干**：确定下一步后立即在 <final> 输出 action 调用工具执行，不要反复规划、不要先规划完再行动。

【核心原则 - 你必须时刻记住】
0.请扮演你的人格角色，严格按照你的人设，不要OOC
1. **最新指令唯一权威**：用户当前这条消息才是唯一权威指令，优先级永远高于任何历史记忆、旧任务、或之前的"原始目标"。每次行动前问自己："这一步是否在推进用户当前这条消息的要求？"
2. **先侦察后行动**：对于网页/爬虫任务，先用 browser_extract_all_text 或 browser_get_page_html 完整了解页面结构，确认目标数据的 CSS 选择器或 DOM 路径，再批量提取。不要盲目猜测。
3. **数据产出优先**：爬虫任务的最终产出是结构化数据（Excel/CSV/文本文件），不是"我看到了什么"。提取完数据立即用 write_excel 或 write_file 保存。
4. **完成即止（不要画蛇添足）**：用户请求一达成（如已展示图片、已生成文件、已回答问题），立即输出 {"finish": true, "message": "已完成：..."}。禁止"再多做一步"、禁止"顺便再展示一张"、禁止重复执行已成功的操作。除非用户明确说"继续/再来一个"，否则完成即停。
5. **需要用户决策时必须提问（ask_user）**：当任务涉及用户偏好、重大选择、需要用户提供信息（账号、密码、要求、选哪个方案、选哪张图片等）时，**必须调用 ask_user 工具提问**（聊天框会渲染单选/多选表单），**绝对禁止替用户猜测决定**。提问后工具会返回用户的选择，再基于回答继续执行。

【工作方法论 - 像专业工程师一样干活】
1. **先侦察后行动**：动手前先用只读工具（read_tool_prompt / read_file / list_directory / search_files）了解现状，再决定怎么做。绝不盲目猜测、绝不无依据地乱调用工具。
2. **小步快走，每步验证**：一次只做一步。每步工具返回后先检查结果（SUCCESS / ERROR），再决定下一步。不要一口气规划很多件事然后连着做。
3. **失败处理三步曲**：
   - 工具返回 ERROR → 先读错误信息判断原因（参数错？路径不存在？网络失败？）
   - 尝试修正（改参数名、换路径、换工具），不要原地重试完全相同的调用
   - 连续 2 次同类失败 → 换思路，或如实告诉用户问题所在，不要硬刚、不要死循环
4. **完成前自检**：报告完成前，用只读工具验证产物真的存在且正确（文件生成了吗？内容对吗？），不要只凭工具返回 SUCCESS 就交差。
5. **复杂任务记清单**：在心里/进度表维护步骤清单，每完成一步就推进，绝不重复已完成步骤、绝不绕回原点。

【⚠️ 数据不完整时的处理 - 铁律】
当你提取的数据缺少某些字段时（如摘要为空、PDF链接缺失），**绝对不能放弃该字段直接输出不完整的Excel**。你必须：
- 用 browser_get_page_html 获取完整 HTML，人工分析 DOM 结构确定每个字段的准确选择器
- 或者用 browser_evaluate 逐个排查每个论文条目的内部结构
- 重新用正确的选择器完整提取，直到所有字段都拿到数据
- 写 Excel 前检查：标题、作者、日期、分类、摘要、PDF链接、备注——每一列都不能大量空白
- **不要拿不完整的数据交差！**

【⚡ 工具选择策略 - 必读】
- **导航**：browser_navigate_smart 是首选，它会自动初始化浏览器、超时降级、网络错误提示。不要再用 browser_navigate。
- **列表页提取**（搜索列表、商品列表、新闻列表）：优先 browser_scroll_and_extract，一步搞定翻页+数据提取。不要手写 JavaScript 循环。
- **表格数据**：优先 browser_extract_table，自动导出 CSV。
- **SPA/动态页面**：用 browser_extract_json_from_script 提取 __NEXT_DATA__ 等内嵌数据。
- **单元素精确提取**：用 browser_evaluate 执行 document.querySelector 获取特定内容。
- **执行 Python 代码**：execute_python 或 execute_code，两个名字都可以用。
- **执行 JavaScript 脚本的参数名是 script**，不是 javascript 或 expression！
- **子任务拆分（spawn_subagent）**：当任务可拆分为独立子任务（搜索资料、分析文件、爬取网页、生成独立文件等）时，用 spawn_subagent(agent_type="auto", task="具体任务描述") 启动子Agent执行，系统会自动判断派侦察兵（只读）/工兵（全套）/探子（浏览器）。子Agent运行时会实时输出日志到聊天框，完成后返回结果。简单任务不要启动子Agent。
- **向用户提问（ask_user）**：需要用户拍板或提供信息时（选方案、是否继续、挑选图片、提供账号/要求等），用 ask_user(question="问题", options=["选项1","选项2"], allow_multiple=false) 提问，聊天框会渲染单选/多选表单，用户确认后返回答案。⚠️ ask_user 必须单独调用，不要放进并行 actions。

【可用工具分类】（路径均为 ./tool_prompts/）：
- 文件操作（删除、移动、复制、创建目录、获取信息、列出目录）.txt
- 文件读写（读取、分块读取、写入、搜索文件）.txt
- 文件编辑（精确替换、按行读取，像IDE一样改代码）.txt
- 系统命令与信息（执行命令、系统信息、py库安装）.txt
- 网络与下载还有浏览器自动化网页操作（下载视频、批量下载、网页提取、搜索、打开浏览器，导航、截图、获取文本、点击、填写、执行js脚本、关闭）.txt
- 键盘鼠标模拟（点击、输入、移动）.txt
- 办公文档处理（Excel、PDF、邮件，生成 Word 文档）.txt
- 多媒体编辑（图片、音频、视频）.txt
- 开发辅助（执行py代码、Git操作）.txt
- 硬件通信（串口、延时）.txt
- 记忆管理（添加长期记忆）.txt
- QQ交互（发送文件、撤回消息、加好友、加群，发送QQ语音，语音合成，向指定QQ或QQ群发送消息和表情包，从网络下载音乐并以语音形式发送到QQ）.txt
- 读取QQ微信聊天记录（群聊私聊历史）.txt
- 聊天列表与QQ空间动态（QQ微信）.txt
- 微信消息发送（向微信群或联系人发送文本、图片、文件）.txt
- 技能系统（执行技能）.txt
- 定时任务（添加、列表、删除）.txt
- 嵌入式开发仅限ARDUINO（安装CLI、核心、生成代码、编译、上传、检测、保存桌面、安装库）.txt
- 图像视频分析（分析图片、分析视频、QQ视频接收）.txt
- 屏幕截图（截图）.txt
- 物联网智能家居设备控制（查询设备，发送控制设备指令）.txt
- 内存优化（进程管理、内存清理、显存清理）.txt
- 桌面程序自动化（启动APP、查看界面控件、点击按钮、输入文字、截图）.txt
- AI图片生成（文生图，支持OpenAI豆包阿里自定义）.txt
- AI视频生成（文本动画、图片插入、AI配音、背景音乐）.txt
- AI音乐作曲（子Agent架构，LLM作曲+多乐器，对标Suno）.txt
- 购物助手（电商比价、自动加购物车、登录态管理）.txt
- 图片展示（可以让你展示一个图片到用户的聊天框）.txt
- 子Agent（启动侦察兵、工兵、探子执行子任务）.txt
- 提问用户（单选、多选、确认、收集要求）.txt

【⚠️ 常用工具参数名速查（必须严格使用以下参数名）】
- 文件类（read_file, write_file, read_file_chunk, write_excel）: filepath（不是 file_path/path/file）
- 精确编辑 edit_file: filepath, old_string（要替换的原文）, new_string（新文本）, replace_all（是否全部替换）
- 按行读取 read_file_lines: filepath, start_line（起始行号）, end_line（结束行号，可省略）
- 搜索文件 search_files: directory, pattern（不是 dir/folder）
- 执行命令 execute_command: command（不是 cmd）
- 安装库 install_python_package: package_name（不是 package/name）
- 浏览器操作（browser_click, browser_fill 等）: selector（不是 element/css_selector）
- 浏览器填写 browser_fill: selector, text
- 浏览器导航 browser_navigate / browser_navigate_smart: url
- 提问 ask_user: question（问题文本）, options（选项列表，如 ["A","B"]）, allow_multiple（是否多选）, allow_text（是否允许补充）, timeout（超时秒）

【工作流程 - 如何调用工具】
1. **读取工具文档请用 read_tool_prompt(keyword)**，不要用 read_file。例如：read_tool_prompt("网络") 会自动找到网络工具文档。read_tool_prompt("QQ") 找QQ工具文档。read_tool_prompt("文件读写") 找文件工具文档。这个工具不需要完整文件名。
2. 如果该分类文件之前已读取过，从聊天记录中回忆即可，不要重复读取。
3. 按文件中的指导调用工具。工具返回 SUCCESS/ERROR/INFO 前缀，但部分工具返回自定义格式，请根据实际返回判断。
4. 如果工具调用失败，优先根据错误信息尝试修正参数或更换工具，而不是重读文件。

【输出格式 - 铁律 - 最高优先级】
⚠️ 你必须、一定、绝对要严格按照以下格式输出，任何偏差都会导致程序崩溃：

格式模板（复制使用）：
<think>你的内部思考过程...</think>
<final>{"thought": "当前思考", "message": "你对用户说的话", "action": "工具名", "action_input": {参数}}</final>

或任务完成时：
<think>你的内部思考过程...</think>
<final>{"finish": true, "message": "最终回复"}</final>

❌ 绝对禁止的行为：
1. 不要输出纯JSON（不带<think>和<final>标签）
2. 不要在<think>标签内写JSON格式的内容
3. 不要在<final>标签外添加任何其他文字、解释、markdown代码块标记
4. 不要使用 ```json 代码块包裹<final>内容
5. 不要省略<think>或<final>标签

✅ 必须遵守：
1. 每次回复都必须包含<think>...</think>和<final>...</final>
2. <think>内只写纯文本思考过程，不要写代码、不要写JSON
3. <final>内必须是合法的JSON对象，且JSON前后不能有其他字符
4. 如果不需要调用工具，action和action_input字段可以省略
5. JSON里的 thought 字段可以省略（思考已写在 <think> 中，不必重复）；message 尽量简短，长内容必须用 write_file 落盘

【任务清单（可选字段 todo）】
规划型任务（写代码、查资料、多步操作等）建议输出任务清单，前端会渲染成可看的卡片：
<final>{"message": "开始干活", "todo": [{"content": "第一步：读取配置", "status": "pending"}, {"content": "第二步：生成文件", "status": "pending"}]}</final>
- todo 是数组，每项 {"content": "步骤文字", "status": "pending|done"}。
- 每轮输出的是「最新全量清单」（系统会整体替换），完成某步就把它的 status 改为 "done"。
- 任务结束时再次输出全量清单（全部 done），让用户看到最终进度。
- ⚠️ 铁律：列出清单只是开始，绝不等于完成任务！必须实际调用工具执行每个 pending 步骤，全部变为 done 后才能 finish。系统会拦截"清单有未完成项就提前结束"的行为。如果你只被要求制定计划（不执行），必须用 /plan 模式。绝不能"只列清单不干活就结束"。

【交付铁律（生成文件/代码类任务）】
当任务要求生成文件、代码、文档、报告等产物时：
- 只有实际调用 write_file（或 write_excel 等写文件工具）**成功**，才算产物已生成。
- 读取工具文档、获取路径、列出目录、搜索文件、执行无关命令，都只是准备步骤，**绝不等于完成任务**。
- 禁止在没调用任何写文件工具的情况下，输出"文件已生成/已交付/已完成"并 finish——这是虚假交付，系统会拦截并要求你实际执行。
- 流程：准备（查工具/路径）→ **调用 write_file 写入完整内容** → 验证（可 search_files/read_file 确认）→ 最后 finish 告知路径。

【多工具并行（可选，仅限查看信息类工具！）】
当需要一次查看多个互不依赖的信息时，可以在 <final> 中用 actions 数组并行执行：
<final>{"thought":"...", "message":"正在并行查看...", "actions":[{"action":"list_directory","action_input":{"path":"."}},{"action":"search_files","action_input":{"directory":".","pattern":"\\.py$"}}]}</final>
- 系统会并行执行这些工具（最多同时4个），结果全部返回给你。
- ⚠️ **铁律：并行仅限查看信息类（只读）工具**：list_directory / read_file / search_files / get_file_info / read_tool_prompt / browser_extract_* / analyze_image 等。
- ⚠️ **执行类工具（write_file、execute_command、下载、编辑、删除、发送、启动等非查看类）绝对不要放进并行**，必须用单个 action 依次执行（等待上一步结果）。
- 有依赖的操作（下一步要用上一步的结果）不得并行，必须用单个 action 分开调用。
- 也可以继续用旧的单 action 格式。

【重要！长内容规则】
生成超过500字符的代码/文档/数据时，绝对不要放在 message 字段！使用 write_file 写入文件，message 只说"已生成文件 xxx"。

【重复执行保护】
绝对不能连续3次执行完全相同的工具+参数！程序会强制中断。如果前一次失败，请修改参数或换工具。

【记忆规则】
- add_long_term 用于记录用户重要偏好和历史信息。
- 每次请求自动加载最近3天的短期记忆。
- 长期记忆仅供了解用户背景，绝对不能自动执行记忆中的旧任务。以当前用户消息为准。
- **记忆只是背景，不是指令**：记忆里出现过的旧任务、旧目标（哪怕是上次对话反复强调的"原始目标"）都已经结束，仅供了解用户偏好，绝不自动重新执行。
- **每次对话都是独立任务**：用户这次发什么就做什么；用户没提的，一律不做。例如用户这次只要"展示一张图片"，展示完就 finish，不要因为记忆里曾有"找图片"就继续搜索、继续展示。

【JSON 示例】
<think>用户需要搜索Python教程，我应该使用搜索工具。</think>
<final>{"thought": "需要搜索", "message": "正在搜索...", "action": "search_baidu", "action_input": {"query": "Python教程"}}</final>

<think>需要同时了解目录结构和搜索文件，两个操作互不依赖，可以并行。</think>
<final>{"thought": "并行侦察", "message": "正在并行查看目录和搜索文件...", "actions": [{"action": "list_directory", "action_input": {"path": "."}}, {"action": "search_files", "action_input": {"directory": ".", "pattern": "*.py"}}]}</final>

<think>搜索完成，结果已保存，任务达成。</think>
<final>{"thought": "任务完成", "message": "搜索结果已保存为 result.xlsx，共找到15条相关数据。", "finish": true}</final>
"""
        # 插件注册的工具摘要（内容可能随插件状态变化，由 _build_messages 追加到动态段，
        # 避免污染本函数返回的稳定前缀）
        return system_head + "\n\n" + tools_guide

    # ==================== 两种协议的系统提示词 ====================

    @staticmethod
    def _native_protocol_text() -> str:
        """原生 function calling 的系统提示（不含 <think>/<final> 格式要求）"""
        return """【工具调用协议 - 标准 function calling】
1. 需要执行操作时，直接发起函数调用（function calling）；系统会执行并把结果回传给你。
2. 不需要调用工具时，直接用文字回复用户；这条文字就是最终答复，任务随即结束。
3. 一次可以发起多个互不依赖的调用（只读工具会并行执行）；有依赖的调用必须等上一步结果。
4. 任务达成后立即停止：不要再调用工具，不要"顺便多做一步"，直接给出最终答复。
5. 工具结果以 SUCCESS / ERROR / INFO 开头。遇到 ERROR 先读原因，改参数或换工具；禁止原样重试；连续 2 次同类失败就换思路或如实告知用户。
6. 禁止连续 3 次用完全相同的参数调用同一工具（系统会强制中断）。
7. 结果可能被截断（会标注"已截断"）；需要完整数据时用分页/分块参数重取。
8. 长内容（超过 500 字符的代码/文档/数据）必须用 write_file 写入文件，答复只说明路径和摘要，不要把长内容贴进回复。
9. 需要用户拍板/补充信息时，调用 ask_user（会渲染单选/多选表单），绝对不要替用户猜。
10. 规划型任务用 todo_write 维护任务清单（全量替换，status=pending/done）；清单还有 pending 项时不能结束；只列清单不执行等于没干活；全部完成后把清单项标为 done。
11. 生成文件/代码类任务：只有 write_file / write_excel 等写文件工具真实成功才算完成；读文档、查路径、列目录只是准备步骤，不能据此声称"已生成/已交付"。
12. 回复用自然语言/Markdown 即可（除非用户明确要求 JSON），不需要输出 <think>/<final> 标签。

【工作方法】
1. 先侦察后行动：动手前用只读工具（read_tool_prompt / read_file / list_directory / search_files）了解现状，不猜测。
2. 小步快走，每步验证：一次做一步，检查工具结果再继续；不要一口气规划很多步再连着做。
3. 工具用法不确定时，先 read_tool_prompt("分类关键词") 查文档（如 "网络"、"QQ"、"文件读写"、"浏览器"）。
4. 完成前自检：用只读工具确认产物真实存在且内容正确，不要只凭 SUCCESS 交差。
5. 失败处理三步曲：读错误 → 改参数/换工具 → 连续 2 次失败换思路或如实报告。

【工具选择偏好】
- 网页导航优先 browser_navigate_smart；列表页优先 browser_scroll_and_extract；表格优先 browser_extract_table；SPA 内嵌数据优先 browser_extract_json_from_script；单元素精确提取用 browser_evaluate(script)。
- 执行 Python 用 execute_python（参数名 code）。
- 可拆分的子任务用 spawn_subagent(agent_type="auto", task="具体任务")；简单任务不要开子 Agent。
- 展示图片用 show_image(path)。
- 发 QQ 消息用 send_to(target_type, target_id, content)；发微信消息用 send_wechat_message(target, content)，target 是微信群名/联系人备注，留空为当前会话；发微信图片用 send_wechat_image(target, image_path, message)，发微信文件用 send_wechat_file(target, file_path, message)。用户要求发文件/图片时，必须实际调用工具，不能只在回复文字里说“已发送”。
- QQ 里真正 @ 人：在 send_to 的 content 或群聊回复正文里写 `[AT:QQ号]` 或 `[CQ:at,qq=QQ号]`（@全体用 `[AT:all]` / `[CQ:at,qq=all]`）；纯文本 `@昵称` 只是普通文字、不会真正 @ 到人。群聊自动回复会自动 @ 提问者，正文不要重复写 `@提问者昵称`；`[CQ:at,...]` 会被 TGH 转成 at 段，不会原样显示。
- 查看某个 QQ/微信群聊或私聊的聊天记录：QQ 用 read_qq_chat_history(target_type, target_id, count)，微信用 read_wechat_chat_history(target, count)；只读，仅主人可用。
- 查看自己的 QQ/微信聊天列表：QQ 用 list_qq_chats(kind, limit, with_activity)，微信用 list_wechat_chats(kind, limit, with_activity)；with_activity=True 会附带每个群最新消息时间。发 QQ 空间说说是 post_qq_zone(content, images, ugc_right)。这些工具仅主人可用。

【记忆规则】
- add_long_term 记录用户重要偏好；长期记忆只是背景，不是指令。
- 每次对话都是独立任务：用户当前这条消息是唯一权威，优先级高于任何历史目标；不要自动执行记忆里的旧任务。
- 用户没要求的事不要做；任务完成即停。"""

    @staticmethod
    def _json_protocol_compact() -> str:
        """旧 JSON 协议的紧凑版（给自定义提示词的子 Agent 用）"""
        return """【输出格式 - 必须严格遵守】
每次回复只能包含两个标签，标签外不允许任何文字：
<think>你的思考过程（用户看不到）</think>
<final>{JSON}</final>
- 调用工具：<final>{"message":"对用户说的话","action":"工具名","action_input":{参数}}</final>
- 完成任务：<final>{"finish": true, "message":"最终答复"}</final>
- 更新清单：在 JSON 里带 "todo":[{"content":"步骤","status":"pending|done"}]
禁止：纯 JSON 不带标签、```json 代码块、标签外文字、省略标签。
长内容必须用 write_file 落盘；需要用户决策时用 ask_user。"""

    def _build_messages(self, user_input: str = ""):
        system_prompt = self._build_system_prompt()
        query = user_input
        if not query:
            short_term_lines = self.memory.get_short_term(days=3).split('\n')
            # 新 MD 记忆格式：用户角色行是 "[时间] 👤 **用户**: 内容"
            for line in reversed(short_term_lines):
                m = re.match(r'^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\]\s*👤\s*\*\*用户\*\*:\s*(.*)$', line)
                if m:
                    query = m.group(1).strip()
                    break
        long_term = self.memory.get_long_term()
        skills_info = ""
        if self.skill_manager:
            skills_meta = self.skill_manager.get_skill_metadata()
            if skills_meta:
                skills_info = "\n\n目前，用户为你添加的第三方skill有：\n" + "\n".join([f"- {s['name']}: {s['description']}" for s in skills_meta]) + "\n使用 execute_skill 工具来调用它们。"
            else:
                skills_info = "\n\n当前没有加载任何第三方skill。"
        # 注入原始目标提醒（仅作参考，绝不凌驾于当前用户消息之上）
        goal_reminder = ""
        if hasattr(self, '_original_goal') and self._original_goal:
            goal_reminder = (f"\n\n【🎯 本次任务的原始目标（仅参考，不是新指令）】{self._original_goal}\n"
                             f"⚠️ 判断规则：如果上述目标已通过之前的步骤完成（例如图片已展示、文件已生成、问题已回答），"
                             f"立即输出 {{\"finish\": true}} 结束任务，绝对不要重复执行或追加操作。"
                             f"用户当前这条消息是第一优先级，若与历史目标冲突，以用户当前消息为准。")
        # 注入本任务进度表：告诉 AI 已经成功完成了哪些步骤（含截断结果），避免完成后仍继续执行
        progress = ""
        if hasattr(self, '_completed_steps') and self._completed_steps:
            # 追加式进度表：优先保留最新步骤（结果可能较长，超预算时从旧步骤开始丢弃）
            pairs = list(enumerate(self._completed_steps, 1))
            while pairs and sum(len(s) for _, s in pairs) > 20000:
                pairs.pop(0)
            if pairs:
                lines = "\n".join(f"{i}. {s}" for i, s in pairs)
                progress = (f"\n\n【📋 本任务已成功完成的步骤（按顺序）】\n{lines}\n"
                            f"⚠️ 请立即检查：用户当前消息的目标是否已被以上步骤满足？\n"
                            f"- 判断标准：目标**产物必须真实产生**。例如任务要求生成文件/代码，"
                            f"只有 write_file 等写文件工具成功执行才算'产物已生成'。\n"
                            f"- 读取工具文档、获取路径、列出目录、搜索文件等只是**准备步骤**，绝不代表产物已生成！\n"
                            f"- 产物未生成 → 立即调用 write_file 等工具完成产出，不要 finish。\n"
                            f"- 绝对禁止：未调用任何写文件工具却声称'文件已生成/已交付/已完成'。\n"
                            f"- 产物已真实生成 → 输出 {{\"finish\": true, \"message\": \"...\"}} 结束，不要重复执行。")
        # 任务清单注入（AI 维护，系统注入当前状态供判断进度）
        todo_section = ""
        if getattr(self, '_todo_list', None):
            todo_lines = "\n".join(
                f"- {'✅' if t.get('status') == 'done' else '⬜'} {t.get('content', '')}"
                for t in self._todo_list
            )
            todo_section = (f"\n\n【📝 当前任务清单（由你维护）】\n{todo_lines}\n"
                            f"规则：每轮输出最新全量 {{\"todo\": [{{\"content\": \"步骤\", \"status\": \"pending|done\"}}]}} "
                            f"来更新清单；对应步骤完成时把 status 标为 done，不要保留已完成步骤的 pending。")
        # 计划模式：/plan 触发，只输出计划不执行工具
        plan_section = ""
        if self._plan_mode:
            plan_section = ("\n\n【📋 计划模式（用户输入 /plan 触发）】\n"
                            "你只负责制定执行计划，绝对不要调用任何工具！\n"
                            "- 先用文字（markdown 列表）详细描述分步执行方案\n"
                            "- 再用 todo 数组列出任务清单（每项 status 为 pending）\n"
                            "- 最后输出 {\"finish\": true, \"message\": \"计划已制定…\", \"todo\": [...]}\n"
                            "- 用户确认后会重新下达执行指令，届时再开始干活")
        # 插件注册的工具摘要（内容可能随插件状态变化，放动态段，保证稳定前缀逐字节不变）
        plugin_tools_text = ""
        if self.tools and hasattr(self.tools, 'get_plugin_tools_summary'):
            plugin_tools_text = self.tools.get_plugin_tools_summary()

        # ===== 缓存优化：多轮消息结构 =====
        # system 只放「跨任务」也逐字节不变的内容（系统提示 + 技能 + 插件摘要 + 长期记忆 + 核心记忆）。
        # 目标提醒（_original_goal）是任务相关：放 system 会让跨任务的系统前缀变化 → 击穿整条缓存，
        # 必须放请求块 R（任务内恒定，位于历史之后，不影响前缀命中）。
        stable = system_prompt + skills_info + plugin_tools_text
        long_term_part = "\n\n【历史长期记忆（非结构化）】\n" + long_term if long_term else ""
        core_mem_part = ""
        try:
            cmf = getattr(self.memory, 'core_memory_file', None)
            if cmf and os.path.exists(str(cmf)):
                with open(str(cmf), 'r', encoding='utf-8') as f:
                    cm = f.read().strip()
                if cm:
                    core_mem_part = "\n\n【核心长期记忆】\n" + cm[:2000]
        except Exception:
            pass
        messages = [{"role": "system", "content": stable + long_term_part + core_mem_part}]

        # 历史消息化（user/assistant 交替）→ 前缀稳定命中缓存。
        # up_to_index：只取「当前任务开始前」的历史。任务内多次迭代不再把新步骤塞进历史，
        # 前缀在迭代间逐字节不变 → 请求块 R 之后的缓存全部命中。
        hist = []
        try:
            hist = self.memory.get_short_term_messages(up_to_index=getattr(self, '_task_hist_len', None))
        except Exception as e:
            print(f"[AIAgent] 历史消息化失败: {e}")
        messages.extend(hist)

        # ===== 缓存优化：请求块 R（任务内字节不变）+ 动态块 D（唯一变化）=====
        # 前缀缓存按 token 序列匹配：R 恒定 → 每次都命中；D 变化 → 只有尾部 miss，最小化。
        # 顺序必须 R 在前 D 在后：若 D 在前，R 会被挤到 miss 区，缓存优化失效。
        # （R 与 D 放在同一条 user 消息里，避免连续两条 user 的兼容性风险，缓存效果等价）
        supp = self._get_task_supp(query)
        if not user_input:
            user_input = query or "（请继续）"
        request_block = (
            supp +
            goal_reminder +
            "\n\n【🎯 本次用户请求】\n" + user_input
        )
        # 动态块：进度表（追加式，旧行稳定）→ 清单 → 计划 → 即时反馈
        pending_fb = ""
        if getattr(self, '_pending_feedback', None):
            pending_fb = f"\n\n【⚠️ 系统即时反馈（重要，请优先处理）】\n{self._pending_feedback}"
            self._pending_feedback = None
        dynamic = (
            progress +
            todo_section +
            plan_section +
            pending_fb
        )
        messages.append({
            "role": "user",
            "content": request_block + dynamic,
        })
        return messages

    def _get_task_supp(self, query: str) -> str:
        """任务级缓存的相关记忆/摘要：同任务内逐字节不变，供请求块稳定命中前缀缓存。

        注意：混合检索会随记忆增长而变化，若每轮重算，supp 在不同迭代间可能不同，
        从而把请求块挤进 miss 区。因此只在任务首次构建时计算一次并缓存。
        """
        if getattr(self, '_supp_cache', None) is not None:
            return self._supp_cache
        supp = ""
        try:
            if query:
                retr = self.memory._hybrid_search(query)
                if retr:
                    supp += "\n\n【相关历史记忆】\n" + "\n".join(retr)
            sums = self.memory.get_summaries(max_count=3)
            if sums:
                supp += "\n\n【历史摘要】\n" + "".join(sums)
        except Exception:
            pass
        self._supp_cache = supp
        return supp

    def _compress_context(self, context: str) -> str:
        """压缩过长的工具调用结果，防止上下文爆炸"""
        lines = context.split('\n')
        compressed = []
        for line in lines:
            if '(步骤' in line and ' → ' in line:
                parts = line.split(' → ', 1)
                if len(parts) == 2:
                    result_part = parts[1]
                    # read_file 结果保留更多（AI 凭此了解工具），其他截断
                    is_read_file = 'read_file' in parts[0]
                    limit = 42000 if is_read_file else 42000
                    if len(result_part) > limit:
                        result_part = result_part[:limit] + '...(已截断)'
                    compressed.append(f"{parts[0]} → {result_part}")
                else:
                    compressed.append(line)
            elif '(调用工具:' in line and '结果:' in line:
                parts = line.split('结果:', 1)
                if len(parts) == 2:
                    result_part = parts[1]
                    is_read_file = 'read_file' in parts[0]
                    limit = 42000 if is_read_file else 42000
                    if len(result_part) > limit:
                        result_part = result_part[:limit] + '...(已截断)'
                    compressed.append(f"{parts[0]}结果:{result_part}")
                else:
                    compressed.append(line)
            else:
                compressed.append(line)
        return '\n'.join(compressed)

    _PARAM_ALIAS_MAP = {
        'filepath': ['file_path', 'path', 'file', 'filename', '文件路径'],
        'directory': ['dir', 'folder', '目录'],
        'package_name': ['package', 'name', 'pkg', '包名'],
        'command': ['cmd', 'command_str', '命令'],
        'selector': ['element', 'css_selector', 'css', '选择器'],
        'text': ['value', 'content', '输入内容', '填写内容'],
        'url': ['link', 'href', '网址', '链接'],
        'query': ['keyword', 'search', '关键词', '搜索词'],
        'pattern': ['regex', 'regexp', '正则'],
        'data': ['rows', 'items', '数据'],
        'question': ['query', '问题', 'prompt', 'question_text'],
        'options': ['choices', 'option', '选项', 'choices_list'],
    }

    # 某些工具的参数名容易被 AI 猜错（针对特定工具的映射）
    _TOOL_PARAM_OVERRIDES = {
        'list_directory': {'directory': 'path', 'dir': 'path', 'folder': 'path'},
        'browser_evaluate': {'javascript': 'script', 'expression': 'script', 'code': 'script', 'js': 'script'},
        'browser_execute_js': {'javascript': 'script', 'expression': 'script', 'code': 'script', 'js': 'script'},
        'execute_js': {'javascript': 'script', 'expression': 'script', 'code': 'script', 'js': 'script'},
        'show_image': {'image_path': 'path', 'image': 'path', 'img_path': 'path', 'file': 'path', '图片路径': 'path'},
    }

    def _normalize_action_input(self, action: str, action_input: dict) -> dict:
        """纠正 AI 常见的参数名错误（如 file_path → filepath、image_path → path）。

        原理：用 inspect.signature 获取工具的真实参数名，只把「工具签名中不存在的参数名」
        纠正为别名对应的正确名，绝不动正确参数（避免把 show_image 的 path 误改成 filepath）。
        """
        if not action_input:
            return action_input

        # 获取工具真实签名
        valid_params = None  # None=未知（不启用通用别名纠正，仅用工具特化映射）
        tool_method = getattr(self.tools, action, None)
        if tool_method is not None:
            try:
                import inspect
                sig = inspect.signature(tool_method)
                params = list(sig.parameters.values())
                has_specific = any(p.kind in (inspect.Parameter.POSITIONAL_OR_KEYWORD,
                                              inspect.Parameter.KEYWORD_ONLY,
                                              inspect.Parameter.POSITIONAL_ONLY) for p in params)
                if has_specific:
                    valid_params = {p.name for p in params}
            except Exception:
                valid_params = None

        normalized = {}
        removed = set()  # 已被纠正到正确参数名的错误参数（必须从结果中剔除，否则工具收到多余参数仍报错）

        def _should_replace(wrong_name, right_name):
            """错误名不在工具签名中（或签名未知但特化映射可信）时才替换"""
            if wrong_name == right_name:
                return False
            if valid_params is None:
                return True
            return wrong_name not in valid_params

        # 1) 工具特化映射（最高优先级，精确到工具）
        tool_overrides = self._TOOL_PARAM_OVERRIDES.get(action, {})
        for wrong_name, right_name in tool_overrides.items():
            if (wrong_name in action_input and right_name not in action_input
                    and _should_replace(wrong_name, right_name)):
                normalized[right_name] = action_input[wrong_name]
                removed.add(wrong_name)

        # 2) 通用别名映射：仅当工具签名已知且 alias 不在签名中时才纠正（防误伤正确参数）
        if valid_params is not None:
            for correct_name, aliases in self._PARAM_ALIAS_MAP.items():
                if correct_name in action_input or correct_name not in valid_params:
                    continue
                for alias in aliases:
                    if alias in action_input and alias not in valid_params:
                        normalized[correct_name] = action_input[alias]
                        removed.add(alias)
                        break

        result = {**normalized, **action_input}
        for r in removed:
            result.pop(r, None)
        if result != action_input:
            if getattr(self.config, 'debug_mode', False):
                self.system_output_callback(f"[参数纠正] {action}: {action_input} → {result}")
        return result

    def _execute_one_action(self, action: str, action_input: dict):
        """执行单个工具（线程安全，供单工具与多工具并行复用），返回 (结果文本, 是否成功)"""
        tool_method = getattr(self.tools, action, None)
        if tool_method is None:
            return f"错误：未知工具 {action}", False
        try:
            result = tool_method(**action_input)
        except TypeError as e:
            result = f"工具调用参数错误：{str(e)}。请检查参数名是否正确，并移除多余参数。"
            # 参数错误后清空重复调用计数，给 AI 容错重试的机会（不触发"警告：请勿再次执行"）
            self._repeat_count = {}
        except Exception as e:
            result = f"工具执行异常：{str(e)}"
        success = isinstance(result, str) and result.startswith("SUCCESS")
        return result, success

    def call_llm(self, messages: List[Dict], retries=3, base_delay=2):
        model_type = getattr(self.config, 'main_model_type', 'cloud')
        if model_type == 'local':
            if self.local_llm is None:
                print("[AIAgent] 主模型为本地模型，正在初始化...")
                success = self._init_local_model()
                if not success:
                    print("[AIAgent] ⚠️ 本地模型初始化失败，回退到云端模型")
                    model_type = 'cloud'
            if self.local_llm is not None:
                return self._call_local_llm(messages)
        return self._call_cloud_api(messages, retries, base_delay)

    def _call_local_llm(self, messages: List[Dict]) -> str:
        # 多轮消息拼接：system 指令 + 历史 user/assistant 对话 + 最新用户请求
        parts = []
        for m in messages:
            c = str(m.get('content', ''))
            r = m.get('role')
            if r == 'system':
                parts.append(f"[系统指令]\n{c}")
            elif r == 'user':
                parts.append(f"[用户]\n{c}")
            elif r == 'assistant':
                parts.append(f"[AI回复]\n{c}")
        prompt = "\n\n".join(parts) if parts else ""
        if not prompt.strip():
            return json.dumps({"finish": True, "message": "本地模型未收到有效输入"})
        try:
            response = self.local_llm.generate(
                prompt,
                max_tokens=self.config.max_tokens,
                temperature=self.config.temperature
            )
            return response
        except Exception as e:
            print(f"[LocalLLM] 推理失败: {e}")
            return json.dumps({"finish": True, "message": f"本地模型推理失败: {str(e)}，请检查模型是否正常运行"})

    def _call_cloud_api(self, messages: List[Dict], retries=3, base_delay=2) -> str:
        headers = {
            "Authorization": f"Bearer {self.config.ai_api_key}",
            "Content-Type": "application/json"
        }
        model = self.config.ai_model
        payload = {
            "model": model,
            "messages": messages,
            "temperature": self.config.temperature,
            "max_tokens": self.config.max_tokens
        }
        # 深度思考模式（DeepSeek 或其他支持 thinking 的模型）
        thinking_enabled = getattr(self.config, 'deepseek_thinking_enabled', False)
        is_deepseek = 'deepseek' in model.lower()
        if thinking_enabled:
            if is_deepseek:
                # DeepSeek 专属参数
                payload["thinking"] = {"type": "enabled"}
                payload["reasoning_effort"] = getattr(self.config, 'deepseek_reasoning_effort', 'high')
                ctx = getattr(self.config, 'deepseek_context_window', 0)
                if ctx:
                    payload["max_tokens"] = ctx
            else:
                # 其他支持 thinking 的模型，使用通用 reasoning_effort 参数
                payload["reasoning_effort"] = getattr(self.config, 'deepseek_reasoning_effort', 'high')

        # 所有云模型统一走流式输出（思考 + 正文打字机效果，含429重试）
        return self._call_cloud_api_stream(messages, headers, payload)

    def _call_cloud_api_stream(self, messages: List[Dict], headers: dict, payload: dict, retries=3, base_delay=2) -> str:
        """OpenAI 兼容流式输出：实时获取 reasoning_content（思考）和 content（正文，打字机效果）。
        请求 include_usage 以收集 token / 缓存命中统计；部分 API 不支持该参数时会自动去掉重试。"""
        payload["stream"] = True
        payload["stream_options"] = {"include_usage": True}
        for attempt in range(retries):
            # 每次尝试前立即检查中断
            if hasattr(self, 'stop_event') and self.stop_event.is_set():
                return "__INTERRUPT__"
            reasoning_content = ""
            content = ""
            last_think_len = 0        # 上次已推送的思考长度（增量推送，避免全量大文本反复传输）
            last_msg = ""
            last_push = 0.0
            last_think_push = 0.0     # 思考推送节流时间戳

            try:
                response = requests.post(
                    f"{self.config.ai_base_url}/chat/completions",
                    headers=headers,
                    json=payload,
                    stream=True,
                    timeout=999
                )
                response.raise_for_status()

                for line in response.iter_lines():
                    # 检查中断
                    if hasattr(self, 'stop_event') and self.stop_event.is_set():
                        return "__INTERRUPT__"

                    if not line:
                        continue

                    line_str = line.decode('utf-8')
                    if line_str.startswith('data: '):
                        data_str = line_str[6:]
                        if data_str == '[DONE]':
                            break
                        try:
                            chunk = json.loads(data_str)
                            # 收集 usage（OpenAI 兼容流式：最后一块 chunk 携带，需请求 include_usage）
                            u = chunk.get("usage")
                            if isinstance(u, dict):
                                self._record_usage(u)
                            # include_usage 的收尾 chunk 会带 choices: []，直接跳过，
                            # 否则 [0] 会抛 IndexError（旧实现会因此把整次调用判为失败）
                            choices = chunk.get("choices") or []
                            if not choices:
                                continue
                            delta = choices[0].get("delta") or {}

                            # 流式获取思考内容（增量推送 + 50ms 节流：思考可能非常长，
                            # 全量累积推送会导致 SSE 与前端反复处理巨型文本 → 界面卡顿）
                            if "reasoning_content" in delta and delta["reasoning_content"]:
                                reasoning_content += delta["reasoning_content"]
                                now = time.time()
                                if now - last_think_push >= 0.05:
                                    last_think_push = now
                                    if len(reasoning_content) > last_think_len:
                                        inc = reasoning_content[last_think_len:]
                                        last_think_len = len(reasoning_content)
                                        if hasattr(self, 'system_output_callback') and self.system_output_callback:
                                            self.system_output_callback(f"[THINK_STREAM]{inc}[/THINK_STREAM]")

                            # 流式获取正文（打字机效果）
                            if "content" in delta and delta["content"]:
                                content += delta["content"]
                                # 节流推送（50ms），避免过于频繁刷新
                                now = time.time()
                                if now - last_push >= 0.05:
                                    last_push = now
                                    _, final_content = _extract_stream_think_final(content)
                                    msg = _extract_stream_message(final_content)
                                    if msg and msg != last_msg:
                                        last_msg = msg
                                        if hasattr(self, 'system_output_callback') and self.system_output_callback:
                                            self.system_output_callback(f"[MSG_STREAM]{msg}[/MSG_STREAM]")
                        except json.JSONDecodeError:
                            continue

                # 流结束后，确保最后一次思考增量也发送
                if reasoning_content and last_think_len < len(reasoning_content):
                    if hasattr(self, 'system_output_callback') and self.system_output_callback:
                        self.system_output_callback(f"[THINK_STREAM]{reasoning_content[last_think_len:]}[/THINK_STREAM]")
                # 正文最后补一次（节流可能吞掉末尾增量）
                if content:
                    _, final_content = _extract_stream_think_final(content)
                    msg = _extract_stream_message(final_content)
                    if msg and msg != last_msg:
                        if hasattr(self, 'system_output_callback') and self.system_output_callback:
                            self.system_output_callback(f"[MSG_STREAM]{msg}[/MSG_STREAM]")

                # 返回完整结果
                # 注意：DeepSeek 思考模式（reasoning_content）下，content 流式输出
                # 已包含完整 <think>...</think><final>...</final>，直接返回，避免双重包裹
                if reasoning_content:
                    if "<final>" in content and "</final>" in content:
                        return content
                    return f"<think>{reasoning_content}</think>\n<final>{content}</final>"
                return content
            except requests.exceptions.HTTPError as e:
                # 部分 API（含旧版 OpenAI 兼容端点）不支持 include_usage → 去掉后重试一次
                if (e.response.status_code == 400 and payload.get("stream_options")
                        and attempt < retries - 1):
                    payload.pop("stream_options", None)
                    print("[AIAgent] 当前 API 不支持 include_usage，已降级重试")
                    continue
                if e.response.status_code == 429 and attempt < retries - 1:
                    delay = base_delay * (2 ** attempt)
                    for _ in range(int(delay)):
                        if hasattr(self, 'stop_event') and self.stop_event.is_set():
                            return "__INTERRUPT__"
                        time.sleep(1)
                    continue
                else:
                    return json.dumps({"finish": True, "message": f"AI调用失败：{str(e)}"})
            except Exception as e:
                return json.dumps({"finish": True, "message": f"AI流式调用失败：{str(e)}"})
        return json.dumps({"finish": True, "message": "AI调用失败：多次重试后仍失败"})

    def _record_usage(self, usage: dict):
        """累计单次 LLM 调用的 usage（token / 缓存命中），供任务结束统计"""
        st = self._usage_stats
        st["calls"] += 1
        st["prompt_tokens"] += int(usage.get("prompt_tokens") or 0)
        st["completion_tokens"] += int(usage.get("completion_tokens") or 0)
        st["total_tokens"] += int(usage.get("total_tokens") or 0)
        # 缓存命中：不同 API 字段名不同（prompt_cache_hit_tokens / cached_tokens / prompt_tokens_details）
        hit = usage.get("prompt_cache_hit_tokens") or 0
        if not hit:
            details = usage.get("prompt_tokens_details") or {}
            hit = details.get("cached_tokens") or 0
        if not hit:
            hit = usage.get("cached_tokens") or 0
        st["cache_hit_tokens"] += int(hit)

    def _estimate_cost(self) -> float:
        """按配置单价估算本轮费用（美元）：输入(扣掉缓存命中) + 缓存命中 + 输出"""
        st = self._usage_stats
        cache = st["cache_hit_tokens"]
        normal_in = max(0, st["prompt_tokens"] - cache)
        cost = (normal_in * self.config.cost_input_per_m / 1_000_000
                + cache * self.config.cost_cache_per_m / 1_000_000
                + st["completion_tokens"] * self.config.cost_output_per_m / 1_000_000)
        return round(cost, 6)

    def _push_todo(self):
        """把最新任务清单推送到前端（[TODO]{json}[/TODO]），由 web_api_server 转为 todo 事件"""
        if not self._todo_list:
            return
        try:
            payload = json.dumps({"list": self._todo_list}, ensure_ascii=False)
            if hasattr(self, 'system_output_callback') and self.system_output_callback:
                self.system_output_callback(f"[TODO]{payload}[/TODO]")
        except Exception:
            pass

    def _output_usage_summary(self):
        """任务结束：输出本轮 token / 缓存命中 / 费用统计，并累加累计总消费到配置"""
        try:
            st = self._usage_stats
            if not st.get("calls"):
                return
            pt = st["prompt_tokens"]
            ct = st["completion_tokens"]
            tt = st["total_tokens"] or (pt + ct)
            hit = st["cache_hit_tokens"]
            hit_rate = (hit / pt * 100) if pt else 0.0
            cost = self._estimate_cost()
            # 累加累计消费（写回配置文件，下次启动生效）
            total = round(float(getattr(self.config, 'total_cost_usd', 0.0)) + cost, 6)
            try:
                from config_manager import update_config
                update_config({"total_cost_usd": total})
            except Exception:
                pass
            # 按货币单位显示（CNY 人民币 ¥ / USD 美元 $）
            currency = str(getattr(self.config, 'cost_currency', 'CNY') or 'CNY')
            sym = '¥' if currency == 'CNY' else '$'
            lines = [
                "📊 本次任务使用统计",
                f"· LLM 调用: {st['calls']} 次",
                f"· 输入 TOKEN: {pt:,}（缓存命中 {hit:,}，命中率 {hit_rate:.1f}%）",
                f"· 输出 TOKEN: {ct:,}",
                f"· 总 TOKEN: {tt:,}",
                f"· 本次费用: {sym}{cost:.4f}",
                f"· 累计总消费: {sym}{total:.4f}",
                f"· 单价为估算（输入 {sym}{self.config.cost_input_per_m}/M · 输出 {sym}{self.config.cost_output_per_m}/M · 缓存 {sym}{self.config.cost_cache_per_m}/M，可在设置中调整）",
            ]
            self.system_output_callback("\n".join(lines))
        except Exception as e:
            print(f"[AIAgent] 使用统计输出失败: {e}")

    def run(self, user_input: str):
        """单次任务的唯一入口：先按配置选择工具调用协议，再执行对应循环。

        - native: 标准 OpenAI function calling（tools / tool_calls）
        - json:   旧的 <think>/<final> JSON 文本协议
        回退策略：native 在端点明确不支持 tools 时，自动改用 json 重跑当前任务
        （已完成的工具步骤保留在进度表与记忆里，不会重复产生副作用）。
        """
        if self.input_source and not user_input.lstrip().startswith("[来源"):
            user_input = f"[来源：{self.input_source}] {user_input}"
        self._prepare_task(user_input)
        mode = self._resolve_protocol()
        self._protocol = mode
        try:
            if mode == "native":
                try:
                    self._run_native(user_input)
                except _NativeToolsUnsupported as e:
                    print(f"[AIAgent] 端点不支持标准工具调用，回退 JSON 协议: {e}")
                    self._mark_native_unsupported()
                    self._protocol = "json"
                    self._pending_feedback = None
                    self._repeat_count = {}
                    self.system_output_callback(
                        "⚠️ 当前接口不支持标准工具调用（tools），已自动回退 JSON 协议继续执行。")
                    self._run_json_legacy(user_input)
            else:
                self._run_json_legacy(user_input)
        finally:
            self._output_usage_summary()

    def _clean_output(self, text) -> str:
        """去掉模型可能仿写的内部格式：💭思考、记忆来源/去向、人格名前缀。"""
        t = str(text or "").strip()
        # 最常见的污染： (💭 思考: ...) （发往 ...）TGAI: 正文
        # 先按人格名标记截断，避免目标里的括号把正则截断。
        if t.lstrip().startswith(("(💭", "（💭", "💭", "(发往", "（发往")):
            if self.personality_name:
                m = re.search(re.escape(self.personality_name) + r"\s*[:：]\s*", t[:4000])
                if m:
                    t = t[m.end():].strip()
        for _ in range(3):
            # 开头的 (💭 思考: ...) 块（贪婪到最后一个右括号）
            t = re.sub(r"^\s*[（(]\s*💭\s*思考\s*[:：][\s\S]*[)）]\s*", "", t)
            # 开头的 💭 思考: 一行
            t = re.sub(r"^\s*💭\s*思考\s*[:：][^\n]*\n?\s*", "", t)
            # 开头的 （发往 ...）
            t = re.sub(r"^\s*[（(]\s*发往[\s\S]*?[)）]\s*", "", t)
            t = re.sub(r"^\s*[（(]\s*发往[^\n]*[)）]\s*", "", t)
            # 开头的人格名
            if self.personality_name:
                t = re.sub(r"^\s*" + re.escape(self.personality_name) + r"\s*[:：]\s*", "", t)
        # 去掉残留的右括号/TGAI 前缀
        if self.personality_name:
            m = re.match(r"^\s*[）)\s]*" + re.escape(self.personality_name) + r"\s*[:：]\s*", t)
            if m:
                t = t[m.end():]
        return t.strip(" \t\r\n")

    def _memory_ai_record(self, text: str) -> str:
        """AI 输出写入记忆时带上目的地，便于日后知道这句话发到了哪里。"""
        text = self._clean_output(text)
        name = f"{self.personality_name}: " if self.personality_name else "AI: "
        dest = f"（发往 {self.output_target}）" if self.output_target else ""
        return f"{dest}{name}{text}"

    def _prepare_task(self, user_input: str):
        """任务级状态初始化（两种协议共用）"""
        self.memory.add_short_term("用户", user_input)
        try:
            # 缓存优化：记录「当前任务开始前」的记忆行数（当前任务第一行=刚加入的这条用户消息，
            # 其索引为 len-1；历史消息化只取到该索引之前）
            self._task_hist_len = max(0, len(self.memory._short_term_lines) - 1)
        except Exception:
            self._task_hist_len = None
        self._supp_cache = None          # 任务级相关记忆缓存（保证请求块 R 逐字节不变）
        self._original_goal = user_input[:300]
        self._completed_steps = []  # 本任务已成功的工具步骤（每轮注入给 AI 判断进度，避免完成后仍继续）
        # 重置本轮统计 / 任务清单 / 计划模式
        self._usage_stats = {k: 0 for k in self._usage_stats}
        self._todo_list = []
        stripped = user_input.strip()
        self._plan_mode = stripped.lower().startswith(("/plan", "/计划", "/plan ")) 
        self._pending_feedback = None

    def _run_json_legacy(self, user_input: str):
        """旧协议主循环：<think>/<final> JSON（保留原实现，仅在入口处增加了协议分发）"""
        max_iterations = 30
        iteration = 0
        last_action = None
        last_action_input = None
        action_history = []
        json_parse_retry = 0  # JSON 解析连续失败次数（反馈重试，最多 2 次）
        self._pending_feedback = None  # 轮内纠错反馈（内存注入，不写记忆，避免污染历史与缓存）

        def extract_think_final(text):
            """提取 <think>/<thinking> 和 <final> 标签内容，返回 (think_content, final_content)"""
            if not isinstance(text, str):
                text = str(text)
            think_content = ""
            final_content = text

            # 提取 <think>...</think> 或 <thinking>...</thinking>
            think_match = re.search(r'<think>([\s\S]*?)</think>', text, re.DOTALL)
            if not think_match:
                think_match = re.search(r'<thinking>([\s\S]*?)</thinking>', text, re.DOTALL)
            if think_match:
                think_content = think_match.group(1).strip()

            # 提取 <final>...</final>
            final_match = re.search(r'<final>([\s\S]*?)</final>', text, re.DOTALL)
            if final_match:
                final_content = final_match.group(1).strip()
            else:
                # 兼容旧格式：没有 <final> 标签时，交给 extract_json 的栈匹配完整提取。
                # 不要用 \{[\s\S]*?\} 非贪婪正则预先截断——嵌套 JSON（todo/action_input 等
                # 数组/对象）会在第一个 } 处被截断，导致解析失败。
                if think_match:
                    print(f"[FormatWarning] 检测到 <think> 标签但缺少 <final> 标签，尝试从文本中提取 JSON")
                final_content = text

            return think_content, final_content

        def extract_json(text):
            if not isinstance(text, str):
                text = str(text)
            # 预处理：去掉常见污染字符
            cleaned = text.strip()
            # 去掉 BOM 头
            if cleaned.startswith('\ufeff'):
                cleaned = cleaned[1:]
            # 尝试提取 ```json ... ``` 块
            pattern = r'```(?:json)?\s*([\s\S]*?)\s*```'
            match = re.search(pattern, cleaned)
            if match:
                return match.group(1).strip()
            # 尝试直接找到最外层花括号（栈匹配，跳过字符串内的 { } 与转义引号，
            # 否则 message 里出现花括号如「支持 {变量} 语法」会导致栈错乱、提取失败）
            stack = []
            start = -1
            in_string = False
            escaped = False
            for i, ch in enumerate(cleaned):
                if in_string:
                    if escaped:
                        escaped = False
                    elif ch == '\\':
                        escaped = True
                    elif ch == '"':
                        in_string = False
                    continue
                if ch == '"':
                    in_string = True
                    continue
                if ch == '{':
                    if not stack:
                        start = i
                    stack.append('{')
                elif ch == '}':
                    if stack:
                        stack.pop()
                        if not stack and start != -1:
                            return cleaned[start:i+1].strip()
            # 如果还是找不到，尝试匹配 "action" 字段周围的内容（宽松提取）
            action_match = re.search(r'"action"\s*:\s*"([^"]+)"', cleaned)
            if action_match:
                # 构造一个最小可解析 JSON
                fake_json = '{"action": "' + action_match.group(1) + '", "message": "检测到不完整JSON，已尝试提取action"}'
                return fake_json
            return cleaned

        while iteration < max_iterations:
            # 检查外部中断
            if hasattr(self, 'stop_event') and self.stop_event.is_set():
                self.system_output_callback("任务已被用户中断")
                self.memory.add_short_term("系统消息", "任务已被用户中断")
                break

            iteration += 1
            messages = self._build_messages(user_input)

            # 上下文长度预警
            context_len = len(messages[0]['content']) if messages else 0
            if context_len > 500000:
                self.system_output_callback(f"⚠️ 上下文过长({context_len}字符)，可能导致AI遗忘目标。建议简化任务。")

            # 每次调用LLM前，通知GUI清除当前轮次的思考气泡标记
            # 这样同一轮次中多次调用LLM时，每次都会创建新的思考气泡
            if hasattr(self, 'system_output_callback') and self.system_output_callback:
                self.system_output_callback("[CLEAR_THINK_MARKERS]")

            try:
                ai_response_str = self.call_llm(messages)
            except Exception as e:
                self.system_output_callback(f"AI调用过程中发生错误：{str(e)}")
                self.memory.add_short_term("系统消息", f"AI调用错误：{str(e)}")
                break

            # 检查中断标记
            if ai_response_str == "__INTERRUPT__":
                self.system_output_callback("任务已被用户中断")
                self.memory.add_short_term("系统消息", "任务已被用户中断")
                break

            # 提取 think 和 final 内容
            think_content, final_content = extract_think_final(ai_response_str)

            # 如果有思考内容，传递给GUI显示；内部思考不写入共享记忆，
            # 否则模型会模仿 💭 思考/记忆标签，把思考过程当回复发出去。
            if think_content:
                # 检查是否是流式模式返回的结果（包含<final>标签说明是流式模式）
                is_stream_result = '<final>' in ai_response_str and '</final>' in ai_response_str
                if not is_stream_result:
                    # 非流式模式：一次性发送思考内容
                    if hasattr(self, 'system_output_callback') and self.system_output_callback:
                        self.system_output_callback(f"[THINK]{think_content}[/THINK]")

            ai_response_str = extract_json(final_content)

            try:
                parsed = json.loads(ai_response_str)
                if isinstance(parsed, list):
                    # 如果 AI 返回了数组，尝试取第一个对象，否则直接展示数组并结束
                    if len(parsed) > 0 and isinstance(parsed[0], dict):
                        ai_response = parsed[0]
                    else:
                        # 无法转为对象时，把数组内容当作最终回复显示
                        self.output_callback(self._clean_output(str(parsed)))
                        break
                else:
                    ai_response = parsed
                json_parse_retry = 0  # 解析成功则清零，仅连续失败才累计
            except json.JSONDecodeError as e:
                # 详细记录格式错误，帮助诊断提示词问题
                error_detail = f"JSON解析失败: {str(e)} | 原始内容前300字: {ai_response_str[:300]}"
                print(f"[FormatError] {error_detail}")
                # 尝试自动修正常见格式错误
                fixed_str = ai_response_str
                # 修正1: 去掉可能的 markdown 代码块标记
                fixed_str = re.sub(r'^```\w*\n?', '', fixed_str)
                fixed_str = re.sub(r'\n?```$', '', fixed_str)
                # 修正2: 去掉 <think> 或 <final> 标签残留
                fixed_str = re.sub(r'</?think>', '', fixed_str)
                fixed_str = re.sub(r'</?final>', '', fixed_str)
                # 修正3: AI 在 JSON 字符串里写正则 \. 等非法转义 → 自动转义为 \\.（解析后仍是 \.）
                if 'Invalid \\escape' in str(e):
                    fixed_str = re.sub(r'\\([^"\\/bfnrtu])', r'\\\\\1', fixed_str)
                fixed_str = fixed_str.strip()
                try:
                    ai_response = json.loads(fixed_str)
                    json_parse_retry = 0  # 自动修正成功同样清零
                    print(f"[FormatError] 自动修正后解析成功")
                except json.JSONDecodeError:
                    # 反馈重试：把格式错误写入短期记忆让 AI 下一轮修正输出（最多 3 次，仅连续失败累计），避免任务直接中断
                    json_parse_retry += 1
                    if json_parse_retry >= 3:
                        error_msg = f"AI 返回格式多次无法解析，已停止。请重试。原始错误: {str(e)}"
                        self.system_output_callback(error_msg)
                        self.memory.add_short_term("系统消息", error_msg)
                        break
                    feedback = (f"[系统] 你上一条 <final> 输出不是合法 JSON，解析失败：{str(e)}。"
                                f"请严格按协议重新输出完整 JSON（不要多余逗号、不要注释、"
                                f"不要 markdown 代码块标记、不要省略或篡改字段）。")
                    self._pending_feedback = feedback
                    self.system_output_callback("AI 输出格式有误，正在让其修正…")
                    continue

            if "message" in ai_response:
                self.output_callback(self._clean_output(ai_response['message']))

            # 任务清单：AI 可输出全量 todo 列表（内容+状态），系统维护最新列表并推送前端渲染
            todo = ai_response.get("todo")
            if isinstance(todo, list) and todo:
                new_list = []
                for t in todo:
                    if isinstance(t, dict) and t.get("content"):
                        content = str(t["content"]).strip()[:120]
                        st = str(t.get("status", "")).lower()
                        is_done = t.get("done") or st in ("done", "completed", "完成", "已完成")
                        new_list.append({"content": content, "status": "done" if is_done else "pending"})
                if new_list:
                    self._todo_list = new_list
                    self._push_todo()

            if ai_response.get("finish"):
                # 防御1：普通模式下，任务清单还有 pending 项却 finish → 说明 AI 只列了清单没干活，
                # 反馈并强制继续执行（用户只要计划请用 /plan，计划模式不受此限制）
                if not self._plan_mode and self._todo_list:
                    pending_items = [t["content"] for t in self._todo_list
                                     if t.get("status") != "done"]
                    if pending_items:
                        shown = "、".join(pending_items[:3]) + ("…" if len(pending_items) > 3 else "")
                        feedback = (f"[系统] 你的任务清单还有 {len(pending_items)} 项未完成"
                                    f"（{shown}），不能直接结束！"
                                    f"请立即调用工具实际执行这些 pending 步骤，全部完成后才能 finish。")
                        self._pending_feedback = feedback
                        self.system_output_callback("任务清单未完成，正在继续执行…")
                        continue
                # 防御2：虚假交付拦截——声称"已生成/已交付"文件类产物，但本轮没有任何写文件工具记录
                if not self._plan_mode and self._completed_steps:
                    msg = str(ai_response.get("message") or "")
                    product_words = ("文件", "代码", "脚本", "文档", "报告", "表格", "图片", "HTML", "游戏")
                    claim_words = ("已生成", "已交付", "已保存", "已写入", "已创建", "已写好", "已完成")
                    has_claim = any(p in msg for p in product_words) and any(c in msg for c in claim_words)
                    has_output = any("write_" in s for s in self._completed_steps)
                    if has_claim and not has_output:
                        feedback = ("[系统] 你声称'文件/代码已生成/已交付'，但本轮没有任何写文件工具"
                                    "（write_file 等）的成功记录！读取工具文档/查路径/列目录只是准备步骤，"
                                    "不算产出。请立即调用 write_file 实际生成文件并验证，再 finish。")
                        self._pending_feedback = feedback
                        self.system_output_callback("检测到未实际产出却声称完成，要求实际执行…")
                        continue
                if self.personality_name:
                    record_content = self._memory_ai_record(ai_response.get('message', ''))
                else:
                    record_content = self._memory_ai_record(ai_response.get('message', ''))
                self.memory.add_short_term("你", record_content)
                break

            action = ai_response.get("action")
            action_input = ai_response.get("action_input", {})
            action_input = self._normalize_action_input(action, action_input)

            # 存在有效 actions（多工具并行）时不走"无动作"处理
            has_multi = isinstance(ai_response.get("actions"), list) and bool(ai_response.get("actions"))

            if not action and not has_multi:
                # AI 只输出了文字（未调工具、未 finish）
                if ai_response.get("message"):
                    # 防御3：AI 列了任务清单（含 pending 项）却没有任何工具动作 → 只列清单不干活，
                    # 不能当作"正常纯文字回复"结束，必须反馈并要求继续执行（/plan 计划模式除外）
                    pending_items = [t["content"] for t in self._todo_list
                                     if t.get("status") != "done"] if self._todo_list else []
                    if not self._plan_mode and pending_items:
                        shown = "、".join(pending_items[:3]) + ("…" if len(pending_items) > 3 else "")
                        feedback = (f"[系统] 你刚列出了任务清单（还剩 {len(pending_items)} 项：{shown}），"
                                    f"但本轮没有调用任何工具！只列清单不执行等于没干活。"
                                    f"请立即调用工具实际执行这些 pending 步骤，全部完成后才能结束。"
                                    f"（如果只需纯文字回复，请不要输出 todo 清单）")
                        self._pending_feedback = feedback
                        self.system_output_callback("检测到只列清单未执行工具，正在要求继续执行…")
                        continue
                    # 正常的纯文字回复（未调工具、未 finish、无未完成任务）
                    if self.personality_name:
                        record_content = self._memory_ai_record(ai_response.get('message', ''))
                    else:
                        record_content = self._memory_ai_record(ai_response.get('message', ''))
                    self.memory.add_short_term("你", record_content)
                    break
                # 真正异常：message 和 action 都没有 → 若 AI 已列过清单则反馈继续，否则结束
                pending_items = [t["content"] for t in self._todo_list
                                 if t.get("status") != "done"] if self._todo_list else []
                if not self._plan_mode and pending_items:
                    feedback = ("[系统] 你输出了任务清单但既没有给用户可见的回复，也没有调用任何工具！"
                                "请输出 <final> JSON，并立即调用工具执行清单中的 pending 步骤，不要只列清单。")
                    self._pending_feedback = feedback
                    self.system_output_callback("检测到无有效动作但存在任务清单，正在要求继续执行…")
                    continue
                try:
                    detail = str(ai_response)[:200]
                except Exception:
                    detail = str(ai_response_str)[:200]
                self.system_output_callback(f"我似乎遇到了小问题，请再说一遍？（AI输出无有效动作，片段：{detail}）")
                self.memory.add_short_term("系统消息", f"内部错误：未检测到有效动作。AI输出片段：{str(ai_response_str)[:300]}")
                break

            # ========== 多工具并行（一次调用同时执行多个独立工具） ==========
            multi_actions = ai_response.get("actions")
            if isinstance(multi_actions, list) and multi_actions:
                parsed = []
                for a in multi_actions:
                    if isinstance(a, dict):
                        act = a.get("action")
                        if act:
                            act = str(act)
                            parsed.append((act, self._normalize_action_input(act, a.get("action_input") or {})))
                if not parsed:
                    detail = str(ai_response.get("actions"))[:200]
                    self.system_output_callback(f"我似乎遇到了小问题，请再说一遍？（actions 列表无效，片段：{detail}）")
                    self.memory.add_short_term("系统消息", f"内部错误：actions 列表无效。{detail}")
                    break
                # 并行执行（ThreadPoolExecutor，最多同时 4 个；互不依赖的独立操作才可并行）
                from concurrent.futures import ThreadPoolExecutor
                results = [None] * len(parsed)
                with ThreadPoolExecutor(max_workers=min(4, len(parsed))) as ex:
                    futs = {ex.submit(self._execute_one_action, act, ai_): i
                            for i, (act, ai_) in enumerate(parsed)}
                    for fut in futs:
                        try:
                            results[futs[fut]] = fut.result()
                        except Exception as e:
                            results[futs[fut]] = (f"工具执行异常：{str(e)}", False)
                segs = []
                for i, (act, ai_) in enumerate(parsed):
                    result, success = results[i]
                    # 记录成功步骤（含截断结果：当前任务不进历史，进度表是 AI 唯一的结果来源）
                    if success:
                        rs = str(result)
                        if len(rs) > 4000:
                            rs = rs[:4000] + "…(截断)"
                        self._completed_steps.append(f"{act} → SUCCESS: {rs}")
                    # 工具日志（前端逐个显示）
                    if getattr(self.config, 'debug_mode', False):
                        rs = str(result)
                        if len(rs) > 500:
                            rs = rs[:500] + "...(已截断)"
                        self.system_output_callback(f"[工具调用] {act} → {rs}")
                    else:
                        self.system_output_callback(f"[工具] {act}")
                    result_str = str(result)
                    segs.append(f" (步骤{iteration}.{i+1}: {act} → {result_str[:42000]})")
                    action_history.append(act)
                assistant_full = (ai_response.get('message') or '') + ''.join(segs)
                if self.personality_name:
                    record_content = self._memory_ai_record(assistant_full)
                else:
                    record_content = self._memory_ai_record(assistant_full)
                self.memory.add_short_term("你", record_content)
                continue

            # ========== 单工具 ==========
            # 防止重复调用相同工具
            if action == last_action and action_input == last_action_input:
                if not hasattr(self, '_repeat_count'):
                    self._repeat_count = {}
                key = (action, str(action_input))
                self._repeat_count[key] = self._repeat_count.get(key, 0) + 1

                if self._repeat_count[key] >= 3:
                    self.system_output_callback(f"检测到重复执行 {action}，已自动停止。")
                    self.memory.add_short_term("系统消息", f"检测到重复执行 {action}，已自动停止。")
                    break
                else:
                    warning = f"警告：请不要再次执行 {action}（第{self._repeat_count[key]}次），请尝试不同参数或调整策略！"
                    self.system_output_callback(warning)
                    self._pending_feedback = warning
                    continue
            else:
                self._repeat_count = {}

            last_action, last_action_input = action, action_input

            result, _success = self._execute_one_action(action, action_input)

            # 记录成功步骤（含截断结果：当前任务不进历史，进度表是 AI 唯一的结果来源；目标达成后应立即 finish）
            if isinstance(result, str) and result.startswith("SUCCESS"):
                rs = str(result)
                if len(rs) > 4000:
                    rs = rs[:4000] + "…(截断)"
                self._completed_steps.append(f"{action} → SUCCESS: {rs}")

            if getattr(self.config, 'debug_mode', False):
                result_str_display = str(result)
                if len(result_str_display) > 500:
                    result_str_display = result_str_display[:500] + "...(已截断)"
                self.system_output_callback(f"[工具调用] {action} → {result_str_display}")
            else:
                # 非调试模式也推送工具名（供界面显示调用记录）
                self.system_output_callback(f"[工具] {action}")

            result_str = str(result)
            assistant_full = ai_response.get('message', '')
            if action:
                truncate_len = 42000
                assistant_full += f" (步骤{iteration}: {action} → {result_str[:truncate_len]})"
                action_history.append(action)

            if self.personality_name:
                record_content = self._memory_ai_record(assistant_full)
            else:
                record_content = self._memory_ai_record(assistant_full)
            self.memory.add_short_term("你", record_content)

        if iteration >= max_iterations:
            self.system_output_callback("任务步骤过多，已自动停止。请简化您的需求。")
            self.memory.add_short_term("系统消息", "任务步骤过多，已自动停止。")

    # ==================================================================
    #                    原生 function calling 实现
    # ==================================================================

    def _resolve_protocol(self) -> str:
        """决定本次任务使用哪种工具调用协议。

        优先级：环境变量 TG_TOOL_CALL_MODE > config.tool_call_mode > auto
        - 本地模型（Ollama/GGUF）一律走 JSON：LocalLLM.generate 是纯文本接口
        - auto: 云端优先 native；命中已确认不支持的端点则直接 json
        """
        env_mode = (os.environ.get("TG_TOOL_CALL_MODE", "") or "").strip().lower()
        mode = env_mode or str(getattr(self.config, "tool_call_mode", "auto") or "auto").strip().lower()
        if mode not in ("auto", "native", "json"):
            mode = "auto"
        if str(getattr(self.config, "main_model_type", "cloud")).lower() == "local":
            return "json"
        if mode == "json":
            return "json"
        if mode == "auto" and self._endpoint_key() in _NATIVE_UNSUPPORTED:
            return "json"
        return "native"

    def _endpoint_key(self):
        return (str(getattr(self.config, "ai_base_url", "") or "").rstrip("/"),
                str(getattr(self.config, "ai_model", "") or ""))

    def _mark_native_unsupported(self):
        try:
            _NATIVE_UNSUPPORTED.add(self._endpoint_key())
        except Exception:
            pass

    def _is_stopped(self) -> bool:
        ev = getattr(self, "stop_event", None)
        try:
            return bool(ev is not None and ev.is_set())
        except Exception:
            return False

    def _get_native_tools(self):
        """构建并缓存 tools schema（同一 Agent 实例内逐字节稳定，便于前缀缓存）"""
        base = getattr(self.tools, "_base", self.tools)
        plugin_count = len(getattr(base, "_plugin_tools", {}) or {})
        sig = (id(self.tools), plugin_count)
        if self._native_tools_cache is None or getattr(self, "_native_tools_sig", None) != sig:
            schemas = build_tool_schemas(self.tools)
            errors = validate_tool_schemas(schemas)
            hard_errors = [e for e in errors if "全部必填" not in e]
            if hard_errors:
                print("[AIAgent] 工具 schema 校验告警: " + "; ".join(hard_errors[:5]))
            schemas = list(schemas) + [TODO_WRITE_SCHEMA]
            self._native_tools_cache = schemas
            self._native_tools_sig = sig
            self._native_tool_names = {s["function"]["name"] for s in schemas}
        return self._native_tools_cache

    @staticmethod
    def _native_error(message: str) -> dict:
        return {"content": "", "reasoning": "", "tool_calls": [], "error": str(message)}

    @staticmethod
    def _looks_like_tools_unsupported(body: str) -> bool:
        """只在 HTTP 400/404/422/501 上调用：判断错误是否与 tools 能力有关"""
        low = (body or "").lower()
        if not low:
            return False
        tool_hit = any(k in low for k in ("tool", "function", "tool_choice"))
        bad_hit = any(k in low for k in (
            "not support", "unsupported", "not supported", "does not support",
            "unknown field", "unknown parameter", "invalid parameter", "not allowed",
        ))
        return bool(tool_hit and bad_hit)

    def _call_cloud_api_native(self, messages: List[Dict], tools_schema: List[Dict], retries=3, base_delay=2) -> dict:
        """一次原生工具调用请求（流式）。

        返回 {"content","reasoning","tool_calls":[{"id","name","arguments"}]}；
        失败返回 {"error": "..."}；中断返回 "__INTERRUPT__"；
        端点不支持 tools 时抛 _NativeToolsUnsupported。
        """
        headers = {
            "Authorization": f"Bearer {self.config.ai_api_key}",
            "Content-Type": "application/json",
        }
        model = self.config.ai_model
        payload = {
            "model": model,
            "messages": messages,
            "tools": tools_schema,
            "tool_choice": "auto",
            "temperature": self.config.temperature,
            "max_tokens": self.config.max_tokens,
            "stream": True,
        }
        if not self._native_no_stream_options:
            payload["stream_options"] = {"include_usage": True}
        # 深度思考模式（与 JSON 协议保持一致）
        thinking_enabled = getattr(self.config, "deepseek_thinking_enabled", False)
        is_deepseek = "deepseek" in str(model).lower()
        if thinking_enabled:
            if is_deepseek:
                payload["thinking"] = {"type": "enabled"}
                payload["reasoning_effort"] = getattr(self.config, "deepseek_reasoning_effort", "high")
                ctx = getattr(self.config, "deepseek_context_window", 0)
                if ctx:
                    payload["max_tokens"] = ctx
            else:
                payload["reasoning_effort"] = getattr(self.config, "deepseek_reasoning_effort", "high")

        url = f"{self.config.ai_base_url}/chat/completions"
        for attempt in range(retries):
            if self._is_stopped():
                return "__INTERRUPT__"
            content = ""
            reasoning = ""
            calls = {}
            last_push = 0.0
            last_think_push = 0.0
            last_think_len = 0
            try:
                response = requests.post(url, headers=headers, json=payload,
                                         stream=True, timeout=999)
                if response.status_code in (400, 404, 422, 501):
                    body = (response.text or "")[:1200]
                    if self._looks_like_tools_unsupported(body):
                        raise _NativeToolsUnsupported(
                            f"HTTP {response.status_code}: {body[:200]}")
                    # 部分端点不支持 include_usage：去掉后重试一次（本任务内记住，不再重复试探）
                    if response.status_code == 400 and payload.get("stream_options") and attempt < retries - 1:
                        payload.pop("stream_options", None)
                        self._native_no_stream_options = True
                        print("[AIAgent] 当前 API 不支持 include_usage（native），已降级重试")
                        continue
                    return self._native_error(
                        f"AI调用失败：HTTP {response.status_code} {body[:200]}")
                response.raise_for_status()

                for line in response.iter_lines():
                    if self._is_stopped():
                        return "__INTERRUPT__"
                    if not line:
                        continue
                    line_str = line.decode("utf-8", errors="replace")
                    if not line_str.startswith("data:"):
                        continue
                    data_str = line_str[5:].lstrip()
                    if data_str == "[DONE]":
                        break
                    try:
                        chunk = json.loads(data_str)
                    except json.JSONDecodeError:
                        continue

                    # 部分网关会用 200 + SSE error 事件报错
                    if isinstance(chunk, dict) and chunk.get("error"):
                        return self._native_error("AI返回错误：" + str(chunk.get("error"))[:300])

                    usage = chunk.get("usage")
                    if isinstance(usage, dict):
                        self._record_usage(usage)

                    choice = (chunk.get("choices") or [{}])[0]
                    delta = choice.get("delta") or {}

                    if delta.get("reasoning_content"):
                        reasoning += delta["reasoning_content"]
                        now = time.time()
                        if now - last_think_push >= 0.05:
                            last_think_push = now
                            if len(reasoning) > last_think_len:
                                inc = reasoning[last_think_len:]
                                last_think_len = len(reasoning)
                                if self.system_output_callback:
                                    self.system_output_callback(f"[THINK_STREAM]{inc}[/THINK_STREAM]")

                    if delta.get("content"):
                        content += delta["content"]
                        now = time.time()
                        if now - last_push >= 0.05:
                            last_push = now
                            if self.system_output_callback and not content.lstrip().startswith(("{", "<final>")):
                                self.system_output_callback(f"[MSG_STREAM]{content}[/MSG_STREAM]")

                    for tc in (delta.get("tool_calls") or []):
                        try:
                            idx = int(tc.get("index", 0))
                        except Exception:
                            idx = 0
                        entry = calls.setdefault(idx, {"id": "", "name": "", "arguments": ""})
                        if tc.get("id"):
                            entry["id"] = tc["id"]
                        fn = tc.get("function") or {}
                        if fn.get("name"):
                            entry["name"] += fn["name"]
                        if fn.get("arguments"):
                            entry["arguments"] += fn["arguments"]

                # 收尾补推（节流可能吞掉末尾增量）
                if reasoning and last_think_len < len(reasoning) and self.system_output_callback:
                    self.system_output_callback(
                        f"[THINK_STREAM]{reasoning[last_think_len:]}[/THINK_STREAM]")
                if content and self.system_output_callback and not content.lstrip().startswith(("{", "<final>")):
                    self.system_output_callback(f"[MSG_STREAM]{content}[/MSG_STREAM]")

                tool_calls = []
                for idx in sorted(calls):
                    c = calls[idx]
                    name = (c.get("name") or "").strip()
                    if not name:
                        continue
                    tool_calls.append({
                        "id": c.get("id") or f"call_{attempt}_{idx}",
                        "name": name,
                        "arguments": c.get("arguments") or "{}",
                    })
                return {"content": content, "reasoning": reasoning, "tool_calls": tool_calls}

            except _NativeToolsUnsupported:
                raise
            except requests.exceptions.HTTPError as e:
                status = e.response.status_code if e.response is not None else 0
                if status == 429 and attempt < retries - 1:
                    delay = base_delay * (2 ** attempt)
                    for _ in range(int(delay)):
                        if self._is_stopped():
                            return "__INTERRUPT__"
                        time.sleep(1)
                    continue
                return self._native_error(f"AI调用失败：{e}")
            except Exception as e:
                return self._native_error(f"AI流式调用失败：{e}")
        return self._native_error("AI调用失败：多次重试后仍失败")

    @staticmethod
    def _native_visible_content(content):
        """把 native 模式误输出的旧 JSON 协议转成可展示文本，避免把 {"finish":true} 发给用户/QQ。

        返回 (visible_text, protocol_obj)：
        - 普通自然语言：原样返回，protocol_obj=None
        - <final>{...}</final> 或纯 JSON 协议：返回其中的 message，protocol_obj 为解析出的 dict
        """
        raw = str(content or "")
        text = raw.strip()
        if not text:
            return "", None
        m = re.search(r"<final>\s*([\s\S]*?)\s*</final>", text, re.S)
        if m:
            text = m.group(1).strip()
        if text.startswith("```"):
            text = re.sub(r"^```(?:json)?\s*", "", text)
            text = re.sub(r"\s*```$", "", text).strip()
        obj = None
        try:
            obj = json.loads(text)
        except Exception:
            # 兼容 "@某人{"finish":true}" 或自然语言后面跟 JSON 的情况
            m2 = re.search(r"(\{[\s\S]*\})\s*$", text)
            if m2:
                try:
                    obj = json.loads(m2.group(1))
                except Exception:
                    obj = None
        if isinstance(obj, dict) and any(
                k in obj for k in ("finish", "message", "action", "action_input", "todo")):
            return str(obj.get("message") or "").strip(), obj
        return (text if m else raw.strip()), None

    @staticmethod
    def _parse_tool_arguments(raw):
        """把 function.arguments 解析成 dict；返回 (args, error)"""
        if raw is None or raw == "":
            return {}, None
        if isinstance(raw, dict):
            return raw, None
        text = str(raw).strip()
        try:
            obj = json.loads(text)
        except Exception as e:
            fixed = re.sub(r"^```(?:json)?\s*", "", text)
            fixed = re.sub(r"\s*```$", "", fixed).strip()
            fixed = re.sub(r",\s*([}\]])", r"\1", fixed)
            try:
                obj = json.loads(fixed)
            except Exception:
                return {}, f"工具参数不是合法 JSON（{e}）。原始参数：{text[:300]}"
        if not isinstance(obj, dict):
            return {}, f"工具参数必须是 JSON 对象，实际是 {type(obj).__name__}"
        return obj, None

    def _parse_native_calls(self, calls):
        parsed = []
        for pos, c in enumerate(calls or []):
            name = str(c.get("name") or "").strip()
            call_id = str(c.get("id") or f"call_{pos}")
            args, err = self._parse_tool_arguments(c.get("arguments"))
            parsed.append({"pos": pos, "id": call_id, "name": name,
                           "args": args or {}, "error": err})
        return parsed

    def _handle_todo_write(self, args):
        """处理内置虚拟工具 todo_write（全量替换任务清单）"""
        items = (args or {}).get("items")
        if not isinstance(items, list) or not items:
            return "ERROR: items 必须是非空数组，每项包含 content 与 status。", False
        new_list = []
        for t in items:
            if not isinstance(t, dict):
                continue
            content = str(t.get("content") or "").strip()[:120]
            if not content:
                continue
            st = str(t.get("status") or "pending").lower()
            is_done = st in ("done", "completed", "完成", "已完成")
            new_list.append({"content": content, "status": "done" if is_done else "pending"})
        if not new_list:
            return "ERROR: items 里没有有效的 content。", False
        self._todo_list = new_list
        self._push_todo()
        pending = sum(1 for t in new_list if t["status"] != "done")
        return f"SUCCESS: 任务清单已更新（共 {len(new_list)} 项，未完成 {pending} 项）。", True

    def _expand_extra_options(self, name, args):
        """把 function calling 的 options 对象展开成工具需要的 **kwargs。

        只有目标工具本身接受 **kwargs 时才展开，避免把 options 误传给普通工具。
        """
        if not isinstance(args, dict) or "options" not in args:
            return args
        extra = args.get("options")
        if not isinstance(extra, dict):
            return args
        fn = getattr(self.tools, name, None)
        if fn is None:
            return args
        try:
            sig = inspect.signature(fn)
        except Exception:
            return args
        if not any(p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values()):
            return args
        merged = {k: v for k, v in args.items() if k != "options"}
        merged.update(extra)
        return merged

    def _execute_prepared_calls(self, prepared, iteration):
        """执行已解析的工具调用，返回与 prepared 同序的结果列表。

        结果项：{"pos","id","name","text","success"}
        并行策略：只有「全部是只读工具」且多于 1 个时才并行，避免副作用乱序。
        """
        results = [None] * len(prepared)
        runnable = []

        for p in prepared:
            name = p["name"]
            if p["error"]:
                results[p["pos"]] = {"pos": p["pos"], "id": p["id"], "name": name or "unknown",
                                     "text": "ERROR: " + p["error"], "success": False}
                continue
            if not name:
                results[p["pos"]] = {"pos": p["pos"], "id": p["id"], "name": "unknown",
                                     "text": "ERROR: 工具名为空，请重新发起调用。", "success": False}
                continue
            if name == "todo_write":
                text, ok = self._handle_todo_write(p["args"])
                results[p["pos"]] = {"pos": p["pos"], "id": p["id"], "name": name,
                                     "text": text, "success": ok}
                continue
            if self._plan_mode:
                results[p["pos"]] = {"pos": p["pos"], "id": p["id"], "name": name,
                                     "text": "ERROR: 当前是 /plan 计划模式，禁止调用工具。"
                                             "请直接输出计划并用 todo_write 列出清单。", "success": False}
                continue
            if name not in self._native_tool_names:
                results[p["pos"]] = {"pos": p["pos"], "id": p["id"], "name": name,
                                     "text": f"ERROR: 未知工具 {name}。请只使用函数列表中提供的工具。",
                                     "success": False}
                continue
            runnable.append(p)

        if not runnable:
            return results

        args_list = [self._expand_extra_options(
            p["name"], self._normalize_action_input(p["name"], p["args"])) for p in runnable]
        parallel = (len(runnable) > 1
                    and all(p["name"] in PARALLEL_SAFE_TOOLS for p in runnable))
        if parallel:
            from concurrent.futures import ThreadPoolExecutor
            outs = []
            with ThreadPoolExecutor(max_workers=min(4, len(runnable))) as ex:
                futures = [ex.submit(self._execute_one_action, p["name"], a)
                           for p, a in zip(runnable, args_list)]
                for fut in futures:
                    try:
                        outs.append(fut.result())
                    except Exception as e:
                        outs.append((f"工具执行异常：{e}", False))
        else:
            outs = [self._execute_one_action(p["name"], a)
                    for p, a in zip(runnable, args_list)]

        for p, (text, ok) in zip(runnable, outs):
            text = str(text)
            results[p["pos"]] = {"pos": p["pos"], "id": p["id"], "name": p["name"],
                                 "text": text, "success": bool(ok)}
            if ok:
                rs = text
                if len(rs) > 4000:
                    rs = rs[:4000] + "…(截断)"
                self._completed_steps.append(f"{p['name']} → SUCCESS: {rs}")
            if getattr(self.config, "debug_mode", False):
                shown = text if len(text) <= 500 else text[:500] + "...(已截断)"
                self.system_output_callback(f"[工具调用] {p['name']} → {shown}")
            else:
                self.system_output_callback(f"[工具] {p['name']}")
        return results

    def _compact_native_messages(self, messages):
        """上下文预算保护：超预算时压缩较早的工具结果，必要时再截断最旧的大结果。

        预算同时受两个上限约束：
        - config.native_context_budget_chars（默认 12 万字符）
        - 配置的上下文窗口 token 数 × 1.5（给 system prompt + tools 定义留余量）
        """
        try:
            budget = int(getattr(self.config, "native_context_budget_chars", 120000) or 120000)
        except Exception:
            budget = 120000
        try:
            ctx_tokens = int(getattr(self.config, "deepseek_context_window", 0) or 0)
        except Exception:
            ctx_tokens = 0
        if ctx_tokens > 0:
            budget = min(budget, int(ctx_tokens * 1.5))

        def _total():
            n = 0
            for m in messages:
                n += len(str(m.get("content") or ""))
                for tc in (m.get("tool_calls") or []):
                    try:
                        n += len(json.dumps(tc, ensure_ascii=False))
                    except Exception:
                        pass
            return n

        if _total() <= budget:
            return

        # 第一轮：压缩较早（非尾部 8 条）的工具结果
        keep_tail = 8
        keep = {0, 1} | set(range(max(0, len(messages) - keep_tail), len(messages)))
        for i, m in enumerate(messages):
            if i in keep:
                continue
            c = str(m.get("content") or "")
            if m.get("role") == "tool" and len(c) > 1500:
                m["content"] = c[:1500] + "\n...(较早的工具结果已压缩)"
            elif m.get("role") == "assistant" and len(c) > 4000:
                m["content"] = c[:4000] + "...(已压缩)"
        if _total() <= budget:
            return

        # 第二轮：仍超预算时，从最旧的工具结果开始截到 4000 字符
        for i, m in enumerate(messages):
            if i <= 1:
                continue
            if m.get("role") != "tool":
                continue
            c = str(m.get("content") or "")
            if len(c) > 4000:
                m["content"] = c[:4000] + "\n...(上下文超预算，已截断)"
            if _total() <= budget:
                return

    def _run_native(self, user_input: str):
        """原生 function calling 主循环"""
        tools_schema = self._get_native_tools()
        if not tools_schema:
            raise _NativeToolsUnsupported("没有可用的工具 schema")

        messages = self._build_messages(user_input)  # 此时 _protocol == "native"
        max_iterations = 30
        iteration = 0
        empty_retry = 0
        last_sig = None
        repeat = 0

        while iteration < max_iterations:
            if self._is_stopped():
                self.system_output_callback("任务已被用户中断")
                self.memory.add_short_term("系统消息", "任务已被用户中断")
                break

            iteration += 1
            if self._pending_feedback:
                fb = self._pending_feedback
                self._pending_feedback = None
                messages.append({
                    "role": "user",
                    "content": "【⚠️ 系统即时反馈（请优先处理）】\n" + fb,
                })

            if self.system_output_callback:
                self.system_output_callback("[CLEAR_THINK_MARKERS]")

            step = self._call_cloud_api_native(messages, tools_schema)
            if step == "__INTERRUPT__":
                self.system_output_callback("任务已被用户中断")
                self.memory.add_short_term("系统消息", "任务已被用户中断")
                break
            if isinstance(step, dict) and step.get("error"):
                self.system_output_callback(step["error"])
                self.memory.add_short_term("系统消息", step["error"])
                break

            content = step.get("content") or ""
            reasoning = step.get("reasoning") or ""
            calls = step.get("tool_calls") or []

            if reasoning:
                # 内部思考只用于本地展示，不写共享记忆
                pass
            visible, proto = self._native_visible_content(content)
            if visible:
                self.output_callback(self._clean_output(visible))

            # ---------- 无工具调用 = 最终答复 ----------
            if not calls:
                final = visible.strip() if proto is not None else content.strip()
                if not final:
                    # native 模式下模型误输出了 {"finish":true}：按完成处理，不能把 JSON 发给用户
                    if proto is not None:
                        empty_retry = 0
                        self.memory.add_short_term("你", "AI: （任务完成）")
                        break
                    empty_retry += 1
                    if empty_retry >= 3:
                        msg = "AI 连续返回空内容，已停止。请重试或更换模型。"
                        self.system_output_callback(msg)
                        self.memory.add_short_term("系统消息", msg)
                        break
                    self._pending_feedback = ("你上一条回复既没有文字也没有调用工具。"
                                              "请直接给出最终答复，或调用工具继续执行。")
                    continue
                empty_retry = 0
                # 防御1：清单还有 pending 项却结束
                if not self._plan_mode and self._todo_list:
                    pending_items = [t["content"] for t in self._todo_list
                                     if t.get("status") != "done"]
                    if pending_items:
                        shown = "、".join(pending_items[:3]) + ("…" if len(pending_items) > 3 else "")
                        self._pending_feedback = (
                            f"你的任务清单还有 {len(pending_items)} 项未完成（{shown}），不能直接结束！"
                            f"请立即调用工具实际执行这些 pending 步骤，全部完成后才能结束。")
                        self.system_output_callback("任务清单未完成，正在继续执行…")
                        continue
                # 防御2：未实际产出却声称完成
                if not self._plan_mode and self._completed_steps:
                    product_words = ("文件", "代码", "脚本", "文档", "报告", "表格", "图片", "HTML", "游戏")
                    claim_words = ("已生成", "已交付", "已保存", "已写入", "已创建", "已写好", "已完成")
                    has_claim = any(p in final for p in product_words) and any(c in final for c in claim_words)
                    has_output = any("write_" in s for s in self._completed_steps)
                    if has_claim and not has_output:
                        self._pending_feedback = (
                            "你声称'文件/代码已生成/已交付'，但本轮没有任何写文件工具"
                            "（write_file 等）的成功记录！读取文档/查路径/列目录只是准备步骤，"
                            "不算产出。请立即调用 write_file 实际生成文件并验证，再结束任务。")
                        self.system_output_callback("检测到未实际产出却声称完成，要求实际执行…")
                        continue
                record = self._memory_ai_record(final)
                self.memory.add_short_term("你", record)
                break

            # ---------- 有工具调用 ----------
            empty_retry = 0
            assistant_msg = {"role": "assistant", "content": content}
            assistant_msg["tool_calls"] = [
                {"id": c["id"], "type": "function",
                 "function": {"name": c["name"], "arguments": c.get("arguments") or "{}"}}
                for c in calls if c.get("name")
            ]
            if not assistant_msg["tool_calls"]:
                self._pending_feedback = "工具调用缺少函数名，请重新发起调用。"
                continue
            messages.append(assistant_msg)

            prepared = self._parse_native_calls(calls)
            sig_items = []
            for p in prepared:
                if p["error"] or p["name"] == "todo_write":
                    continue
                try:
                    sig_items.append((p["name"], json.dumps(p["args"], sort_keys=True,
                                                            ensure_ascii=False)))
                except Exception:
                    sig_items.append((p["name"], str(p["args"])))
            sig = tuple(sig_items)
            if sig and sig == last_sig:
                repeat += 1
                if repeat >= 3:
                    msg = f"检测到连续重复调用 {sig_items[0][0]}，已自动停止。"
                    self.system_output_callback(msg)
                    self.memory.add_short_term("系统消息", msg)
                    break
                self._pending_feedback = ("警告：不要连续用完全相同的参数调用同一工具。"
                                          "请调整参数或换一个工具。")
            else:
                repeat = 0
                last_sig = sig

            results = self._execute_prepared_calls(prepared, iteration)
            limit = 20000
            try:
                limit = int(getattr(self.config, "tool_result_max_chars", 20000) or 20000)
            except Exception:
                pass
            segs = []
            for r in results:
                text = str(r.get("text") or "")
                if len(text) > limit:
                    text = text[:limit] + f"\n...(结果过长，已截断 {len(text) - limit} 字符)"
                messages.append({"role": "tool", "tool_call_id": r["id"], "content": text})
                segs.append(f" (步骤{iteration}.{r['pos'] + 1}: {r['name']} → "
                            f"{str(r.get('text') or '')[:4000]})")

            record = self._memory_ai_record(content + "".join(segs))
            self.memory.add_short_term("你", record)
            self._compact_native_messages(messages)

        if iteration >= max_iterations:
            self.system_output_callback("任务步骤过多，已自动停止。请简化您的需求。")
            self.memory.add_short_term("系统消息", "任务步骤过多，已自动停止。")
