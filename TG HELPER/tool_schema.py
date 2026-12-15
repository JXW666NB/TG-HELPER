# -*- coding: utf-8 -*-
"""
tool_schema.py —— 从 Tools 类自动生成 OpenAI function calling 工具定义
====================================================================

设计目标：
- 单一事实来源：工具名/参数/类型全部从 `tools.py` 的 `Tools` 类签名与 docstring 推导，
  新增工具不需要再手写一份 schema，避免「文档与实现不一致」。
- 稳定可复现：schema 顺序按类定义顺序，参数按签名顺序；同一份代码生成的 schema
  逐字节一致（便于命中服务端前缀缓存）。
- 对包装器免疫：web_api_server 会用 `MethodType` 包裹部分工具（图片推送），
  包装后实例方法的签名变成 `(*args, **kwargs)`。因此这里优先从 `Tools` 类上取
  原始函数签名，而不是取实例属性。

对外接口：
    build_tool_schemas(tools, allowed=None) -> List[dict]
    validate_tool_schemas(schemas) -> List[str]
    schemas_fingerprint(schemas) -> str
    READONLY_TOOLS

注意：本模块只做静态推导，不执行任何工具。
"""
import hashlib
import inspect
import json
import re
from typing import Any, Dict, List, Optional

# 不属于「可调用工具」的公共成员（基础设施方法 / property）
EXCLUDED_TOOLS = {
    "client",
    "register_plugin_tool",
    "unregister_plugin_tool",
    "get_plugin_tools_summary",
}

# 只读工具：只有全部调用都属于只读集合时，才允许并行执行（安全第一）
READONLY_TOOLS = frozenset({
    "read_file", "read_file_chunk", "read_file_lines", "list_directory", "search_files",
    "get_file_info", "read_tool_prompt", "system_info", "list_processes",
    "list_serial_ports", "list_scheduled_tasks", "query_devices",
    "web_search", "search_baidu", "extract_web_content",
    "browser_get_text", "browser_get_page_html", "browser_get_element_html",
    "browser_extract_all_text", "browser_extract_all_links", "browser_extract_table",
    "browser_extract_json_from_script", "browser_screenshot", "browser_screenshot_full_page",
    "screenshot", "app_screenshot", "app_get_ui_tree",
    "analyze_image", "analyze_video", "analyze_web_video",
    "shop_status", "shop_login_status", "shop_diag", "shop_cart", "shop_compare",
    "local_model_recommend",
})

# 可并行的只读工具：除「只读」外还必须线程安全。
# 浏览器（Playwright sync API 线程绑定）、截图/桌面自动化、电商队列等工具一律串行，
# 否则并发调用会触发 "cannot switch to a different thread" 或抢占同一个浏览器实例。
PARALLEL_SAFE_TOOLS = frozenset({
    "read_file", "read_file_chunk", "read_file_lines", "list_directory", "search_files",
    "get_file_info", "read_tool_prompt", "system_info", "list_processes",
    "list_serial_ports", "list_scheduled_tasks", "query_devices",
    "web_search", "search_baidu", "extract_web_content",
    "analyze_image", "analyze_video", "analyze_web_video",
})

# 参数名 → 中文说明（覆盖 157 个参数里的高频项，其余回退为参数名本身）
PARAM_DOCS = {
    "filepath": "文件路径（绝对路径或相对工作目录的路径）",
    "file_path": "文件路径",
    "path": "路径",
    "directory": "目录路径",
    "output_path": "输出文件路径",
    "output_dir": "输出目录",
    "input_path": "输入文件路径",
    "project_dir": "工程目录",
    "repo_path": "Git 仓库路径",
    "pattern": "文件匹配模式或正则（如 *.py 或 \\.txt$）",
    "old_string": "要被替换的原文（必须与文件内容精确匹配）",
    "new_string": "替换后的新文本",
    "replace_all": "是否替换全部匹配（默认 false 只替换第一处）",
    "start_line": "起始行号（从 1 开始）",
    "end_line": "结束行号（含）",
    "start": "起始行号/位置",
    "chunk_size": "每次读取的最大字符数",
    "content": "要写入或发送的完整内容",
    "text": "文本内容",
    "command": "要执行的系统命令",
    "cwd": "命令的工作目录",
    "package_name": "Python 包名",
    "selector": "CSS 选择器（如 #id、.class、div > a）",
    "url": "目标网址（含 http/https）",
    "urls": "网址列表",
    "script": "要执行的 JavaScript 代码",
    "code": "要执行的 Python 代码",
    "query": "搜索关键词/查询串",
    "keyword": "关键词",
    "question": "向用户提出的问题",
    "options": "选项列表（如 [\"A\", \"B\"]）",
    "allow_multiple": "是否允许多选",
    "allow_text": "是否允许用户补充文字",
    "timeout": "超时秒数",
    "port": "端口号或串口名（如 COM3）",
    "baudrate": "串口波特率",
    "seconds": "等待秒数",
    "x": "屏幕 X 坐标",
    "y": "屏幕 Y 坐标",
    "button": "鼠标按键（left/right/middle）",
    "clicks": "点击次数",
    "interval": "间隔秒数",
    "device_name": "设备名称（与设备列表中的名字一致）",
    "target_type": "目标类型（private/group 等）",
    "target_id": "目标 ID（QQ 号或群号）",
    "message": "消息文本",
    "agent_type": "兵种：侦察兵/工兵/探子/auto（auto 由系统按任务判断）",
    "task": "子任务描述（要具体、可执行）",
    "max_depth": "子 Agent 嵌套深度上限（默认 2）",
    "platform": "平台标识（jd/taobao/pdd）",
    "title": "标题",
    "prompt": "生成提示词/指令",
    "duration": "时长（秒）",
    "wait_until": "等待条件（load/domcontentloaded/networkidle）",
    "max_items": "最多提取条数",
    "max_chars": "最大字符数",
    "num_results": "返回结果数量",
    "size": "尺寸（如 1024x1024）",
    "voice": "音色名称",
    "sheet_name": "工作表名",
    "columns": "列名列表",
    "data": "数据（二维数组或文本）",
    "to": "收件人邮箱",
    "operation": "操作类型",
    "state": "开关状态（on/off 或 true/false）",
    "safe": "浏览器安全模式（true 会拦截 eval 等危险调用）",
    "summarize": "是否让 AI 总结内容",
    "n": "数量",
    "count": "数量",
    "name": "名称",
    "params": "参数对象",
    "tool_name": "工具名",
    "description": "说明文本",
    "actor": "执行者",
    "value": "要设置的值",
    "type": "类型",
    "format": "格式",
    "limit": "数量上限",
    "offset": "偏移量",
    "level": "级别",
    "enabled": "是否启用",
    "device": "设备名",
    "model": "模型名",
    "style": "风格",
    "ratio": "比例",
    "image": "图片路径",
    "image_path": "图片路径",
    "video_path": "视频路径",
    "audio_path": "音频路径",
    "source": "源路径/源内容",
    "destination": "目标路径",
    "board_fqbn": "Arduino 开发板 FQBN（如 arduino:avr:uno）",
    "window_title": "窗口标题（支持部分匹配）",
    "proxy_server": "代理地址（如 http://127.0.0.1:7890）",
}

# 工具级参数说明覆盖：优先级高于 PARAM_DOCS
TOOL_PARAM_DOCS = {
    ("browser_fill", "text"): "要填写到输入框的文本",
    ("browser_fill", "selector"): "目标输入框的 CSS 选择器",
    ("browser_click", "selector"): "要点击元素的 CSS 选择器",
    ("browser_navigate", "url"): "要打开的完整网址",
    ("browser_navigate_smart", "url"): "要打开的完整网址（会自动初始化浏览器并等待加载）",
    ("execute_command", "command"): "要执行的命令行（Windows 下等价于 cmd /c）",
    ("show_image", "path"): "要在聊天框中展示的图片路径",
    ("ask_user", "timeout"): "等待用户回答的超时秒数（默认 600）",
    ("spawn_subagent", "task"): "交给子 Agent 的完整任务描述，包含目标、输入与期望输出",
    ("read_tool_prompt", "keyword"): "工具分类关键词，如「网络」「QQ」「文件读写」「浏览器」",
    ("edit_file", "filepath"): "要修改的文件路径",
    ("write_file", "filepath"): "要写入的文件路径（目录不存在会自动创建）",
    ("generate_video", "prompt"): "视频内容描述",
    ("generate_image", "prompt"): "图片内容描述",
}

# 工具描述覆盖（docstring 第一行过于简略或含换行时使用）
TOOL_DESC_OVERRIDES = {
    "read_file": "读取文本文件内容（支持 .txt/.docx/.ino 等），返回文件全文",
    "write_file": "把完整内容写入文件；超过 500 字符的代码/文档必须用本工具落盘",
    "edit_file": "按精确文本替换修改文件（像 IDE 的查找替换），适合小范围改代码",
    "read_file_lines": "按行号范围读取文件，适合精确定位要修改的位置",
    "list_directory": "列出目录下的文件与子目录",
    "search_files": "在目录中按文件名模式/内容正则搜索文件",
    "execute_command": "执行系统命令并返回输出（超时 30 秒）",
    "execute_python": "执行一段 Python 代码并返回结果（沙箱内，不适合长驻进程）",
    "browser_navigate_smart": "打开网页（首选导航工具，自动初始化浏览器、处理超时与网络错误）",
    "browser_extract_all_text": "提取当前页面全部可见文本",
    "browser_get_page_html": "获取当前页面完整 HTML（用于分析 DOM 结构）",
    "browser_scroll_and_extract": "列表页专用：滚动加载并批量提取条目数据",
    "browser_extract_table": "提取页面表格并导出 CSV",
    "browser_evaluate": "在页面中执行 JavaScript 并返回结果（参数名是 script）",
    "read_tool_prompt": "按关键词读取工具用法文档（比 read_file 更省 token，推荐）",
    "ask_user": "向用户提问并等待选择/补充（聊天框渲染表单），需要用户拍板时必须用它",
    "spawn_subagent": "启动子 Agent 执行可独立拆分的子任务，完成后返回结果",
    "add_long_term": "把用户的重要偏好/背景写入长期记忆",
    "generate_image": "AI 文生图，生成图片文件并展示到聊天框",
    "generate_video": "AI 视频生成（文本动画/图片插入/AI 配音/背景音乐）",
    "show_image": "把本地图片展示到聊天框",
    "edit_image": "图片编辑（resize/crop/rotate/grayscale/blur/sharpen）。"
                  "resize 需 options 里的 width/height；crop 需 left/top/right/bottom；rotate 用 degrees",
    "audio_process": "音频处理（convert/cut/volume）。cut 用 options 里的 start_ms/end_ms；"
                     "volume 用 change_db",
    "video_edit": "视频编辑（cut/concat/extract_audio）。cut 用 options 里的 start_time/end_time；"
                  "concat 用 videos 列表",
    "compile_ino": "编译 .ino 项目（需要 board_fqbn，项目目录下需有 .ino 文件）",
}

# 带 **kwargs 的工具：operation 专用参数通过 options 对象传入
_EXTRA_OPTIONS_DESC = ("额外参数（键值对），用于 operation 专用选项。可用键：{keys}；"
                       "例如图片 resize 传 {{\"width\": 800, \"height\": 600}}")

_NAME_RE = re.compile(r"^[a-zA-Z0-9_-]{1,64}$")
_KWARG_GET_RE = re.compile(r"kwargs\s*\.\s*get\(\s*['\"]([A-Za-z_][A-Za-z0-9_]*)['\"]")
_KWARG_ITEM_RE = re.compile(r"kwargs\s*\[\s*['\"]([A-Za-z_][A-Za-z0-9_]*)['\"]")


def _detected_kwargs(fn) -> List[str]:
    """静态扫描函数体里 kwargs.get('x') / kwargs['x'] / kwargs.pop('x') 的键名"""
    try:
        src = inspect.getsource(fn)
    except Exception:
        return []
    names = []
    for regex in (_KWARG_GET_RE, _KWARG_ITEM_RE):
        for m in regex.finditer(src):
            name = m.group(1)
            if name not in names:
                names.append(name)
    # kwargs.pop('x', default) 与 kwargs.get 的键名一致，上面正则覆盖 get/[]，这里补 pop
    for m in re.finditer(r"kwargs\s*\.\s*pop\(\s*['\"]([A-Za-z_][A-Za-z0-9_]*)['\"]", src):
        if m.group(1) not in names:
            names.append(m.group(1))
    return names


def _first_doc_line(obj) -> str:
    doc = inspect.getdoc(obj) or ""
    for line in doc.splitlines():
        line = line.strip()
        if line:
            return line
    return ""


def _is_empty(value) -> bool:
    return value is inspect.Parameter.empty


def _unwrap_optional(ann):
    """Optional[X] / Union[X, None] → X"""
    origin = getattr(ann, "__origin__", None)
    if origin is None and str(ann).startswith("typing.Optional"):
        args = getattr(ann, "__args__", ())
        for a in args:
            if a is not type(None):
                return a
        return str
    if origin is not None and str(origin) in ("typing.Union", "types.UnionType"):
        args = [a for a in getattr(ann, "__args__", ()) if a is not type(None)]
        if len(args) == 1:
            return args[0]
    # PEP 604: X | None
    if hasattr(ann, "__args__") and type(ann).__name__ == "UnionType":
        args = [a for a in ann.__args__ if a is not type(None)]
        if len(args) == 1:
            return args[0]
    return ann


def _type_schema(ann) -> Dict[str, Any]:
    """把 Python 类型注解转成 JSON Schema 片段（只覆盖工具会用到的类型）"""
    if ann is None or _is_empty(ann):
        return {"type": "string"}
    if isinstance(ann, str):
        s = ann.strip().strip("'\"")
        low = s.lower()
        if low in ("str", "string", "text"):
            return {"type": "string"}
        if low in ("int", "integer"):
            return {"type": "integer"}
        if low in ("float", "number", "double"):
            return {"type": "number"}
        if low in ("bool", "boolean"):
            return {"type": "boolean"}
        if low.startswith(("list", "typing.list", "sequence")):
            return {"type": "array", "items": {"type": "string"}}
        if low.startswith(("dict", "typing.dict", "mapping")):
            return {"type": "object"}
        return {"type": "string"}

    ann = _unwrap_optional(ann)
    if ann is str:
        return {"type": "string"}
    if ann is bool:
        return {"type": "boolean"}
    if ann is int:
        return {"type": "integer"}
    if ann is float:
        return {"type": "number"}
    if ann in (list, tuple, set):
        return {"type": "array", "items": {"type": "string"}}
    if ann is dict:
        return {"type": "object"}

    origin = getattr(ann, "__origin__", None)
    if origin in (list, tuple, set) or str(origin) in ("list", "typing.List", "typing.Sequence"):
        args = getattr(ann, "__args__", ())
        item = _type_schema(args[0]) if args else {"type": "string"}
        return {"type": "array", "items": item}
    if origin in (dict,) or str(origin) in ("dict", "typing.Dict", "typing.Mapping"):
        return {"type": "object"}
    return {"type": "string"}


def _param_description(tool_name: str, param_name: str) -> str:
    specific = TOOL_PARAM_DOCS.get((tool_name, param_name))
    if specific:
        return specific
    return PARAM_DOCS.get(param_name, param_name)


def _tool_description(tool_name: str, fn) -> str:
    override = TOOL_DESC_OVERRIDES.get(tool_name)
    if override:
        return override
    line = _first_doc_line(fn)
    if not line:
        line = "调用 %s 工具" % tool_name
    return line[:200]


def _schema_from_callable(tool_name: str, fn, description: Optional[str] = None) -> Dict[str, Any]:
    """从一个可调用对象生成 function schema；签名不可用时返回空参数对象"""
    params: Dict[str, Any] = {}
    required: List[str] = []
    try:
        sig = inspect.signature(fn)
    except (TypeError, ValueError):
        sig = None

    if sig is not None:
        for pname, p in sig.parameters.items():
            if pname in ("self", "cls"):
                continue
            if p.kind in (inspect.Parameter.VAR_POSITIONAL, inspect.Parameter.VAR_KEYWORD):
                continue
            ann = p.annotation
            if _is_empty(ann):
                # 无注解：有默认值就按默认值类型推断，否则按字符串
                if not _is_empty(p.default) and p.default is not None:
                    ann = type(p.default)
                else:
                    ann = str
            prop = dict(_type_schema(ann))
            prop["description"] = _param_description(tool_name, pname)
            params[pname] = prop
            if _is_empty(p.default) and _unwrap_optional(ann) is not type(None):
                required.append(pname)

        # 带 **kwargs 的工具：把 operation 专用参数收进 options 对象
        if any(p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values()):
            keys = _detected_kwargs(fn)
            params["options"] = {
                "type": "object",
                "additionalProperties": True,
                "description": _EXTRA_OPTIONS_DESC.format(
                    keys="、".join(keys) if keys else "见工具文档"),
            }

    schema = {
        "type": "function",
        "function": {
            "name": tool_name,
            "description": description if description else _tool_description(tool_name, fn),
            "parameters": {
                "type": "object",
                "properties": params,
            },
        },
    }
    if required:
        schema["function"]["parameters"]["required"] = required
    return schema


def _class_tool_functions() -> List[tuple]:
    """按类定义顺序返回 (name, function)；不实例化 Tools"""
    try:
        from tools import Tools
    except Exception:
        return []
    result = []
    for name, obj in Tools.__dict__.items():
        if name.startswith("_") or name in EXCLUDED_TOOLS:
            continue
        if isinstance(obj, property):
            continue
        if inspect.isfunction(obj):
            result.append((name, obj))
    return result


def _plugin_tool_entries(tools) -> Dict[str, Dict[str, Any]]:
    """读取插件注册表（兼容 WhitelistTools 包装器）"""
    base = getattr(tools, "_base", tools)
    info = getattr(base, "_plugin_tools", None) or getattr(tools, "_plugin_tools", None) or {}
    return info if isinstance(info, dict) else {}


def build_tool_schemas(tools, allowed: Optional[set] = None) -> List[Dict[str, Any]]:
    """生成 OpenAI `tools` 数组。

    tools: Tools 实例（或 subagents.WhitelistTools 包装器）
    allowed: 可选白名单（子 Agent 用）；None 表示全部可用工具。
             无法通过 getattr 访问的工具会被跳过（包装器会抛 AttributeError）。
    """
    schemas: List[Dict[str, Any]] = []
    seen = set()

    for name, fn in _class_tool_functions():
        if allowed is not None and name not in allowed:
            continue
        try:
            getattr(tools, name)
        except AttributeError:
            continue
        except Exception:
            # 工具属性存在但读取时抛错：保守跳过，避免把不可用工具暴露给模型
            continue
        schemas.append(_schema_from_callable(name, fn))
        seen.add(name)

    for name, info in _plugin_tool_entries(tools).items():
        if name in seen or not isinstance(name, str):
            continue
        if allowed is not None and name not in allowed:
            continue
        try:
            fn = getattr(tools, name)
        except Exception:
            continue
        if not callable(fn):
            continue
        desc = (info or {}).get("description") or None
        schemas.append(_schema_from_callable(name, fn, description=desc))
        seen.add(name)

    return schemas


def validate_tool_schemas(schemas: List[Dict[str, Any]]) -> List[str]:
    """校验生成结果，返回错误列表（空列表=通过）"""
    errors: List[str] = []
    names = set()
    for i, schema in enumerate(schemas):
        try:
            fn = schema["function"]
        except Exception:
            errors.append("第 %d 项缺少 function 字段" % i)
            continue
        name = fn.get("name", "")
        if not _NAME_RE.match(name or ""):
            errors.append("工具名不合法: %r" % name)
        if name in names:
            errors.append("工具名重复: %s" % name)
        names.add(name)
        if not fn.get("description"):
            errors.append("%s 缺少 description" % name)
        params = fn.get("parameters") or {}
        if params.get("type") != "object":
            errors.append("%s 的 parameters.type 必须是 object" % name)
        props = params.get("properties") or {}
        required = params.get("required") or []
        for r in required:
            if r not in props:
                errors.append("%s 的 required 字段 %s 不在 properties 中" % (name, r))
        if required and len(required) == len(props) and len(props) > 8:
            # 不阻断，仅提示：全部必填会让模型难以调用
            errors.append("%s 参数全部必填（%d 个），请检查默认值" % (name, len(props)))
    return errors


def schemas_fingerprint(schemas: List[Dict[str, Any]]) -> str:
    """schema 指纹：用于日志/测试确认多次构建逐字节一致"""
    raw = json.dumps(schemas, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(raw.encode("utf-8")).hexdigest()


def schemas_char_size(schemas: List[Dict[str, Any]]) -> int:
    return len(json.dumps(schemas, ensure_ascii=False, separators=(",", ":")))
