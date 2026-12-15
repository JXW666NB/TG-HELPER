import os
from config_manager import load_config, CONFIG_FILE

class AgentConfig:
    def __init__(self):
        user_config = load_config()
        self.ai_api_key = user_config.get("ai_api_key", "")
        self.ai_base_url = user_config.get("ai_base_url", "https://api.moonshot.cn/v1")
        self.ai_model = user_config.get("ai_model", "kimi-k2.5")
        self.multimodal_model = user_config.get("multimodal_model", self.ai_model)
        self.max_tokens = user_config.get("max_tokens", 8000)
        self.temperature = user_config.get("temperature", 1.0)
        # 多模态备用模型配置
        self.multimodal_enabled = user_config.get("multimodal_enabled", False)
        self.multimodal_api_key = user_config.get("multimodal_api_key", "")
        self.multimodal_base_url = user_config.get("multimodal_base_url", "")
        self.multimodal_max_tokens = user_config.get("multimodal_max_tokens", 8000)
        self.multimodal_temperature = user_config.get("multimodal_temperature", 1.0)
        # 可选配置
        self.email_smtp_server = user_config.get("email_smtp_server")
        self.email_port = user_config.get("email_port", 587)
        self.email_user = user_config.get("email_user")
        self.email_password = user_config.get("email_password")
        self.google_api_key = user_config.get("google_api_key")
        self.google_cse_id = user_config.get("google_cse_id")

        # QQ 对接配置（WebSocket）
        self.qq_websocket_url = user_config.get("qq_websocket_url", "ws://127.0.0.1:6099")
        self.qq_bot_uin = user_config.get("qq_bot_uin", "")
        self.qq_whitelist = user_config.get("qq_whitelist", "")
        self.qq_trigger_words = user_config.get(
            "qq_trigger_words", ["@TGAI", "@机器人", "@小助手"])
        self.qq_owner_id = user_config.get("qq_owner_id", "")
        self.owner_address = user_config.get("owner_address", "")
        self.qq_show_workflow = bool(user_config.get("qq_show_workflow", True))
        self.qq_workflow_full = bool(user_config.get("qq_workflow_full", False))
        self.qq_enabled = user_config.get("qq_enabled", False)
        # 白名单总开关
        self.whitelist_enabled = user_config.get("whitelist_enabled", True)
        # 微信机器人接入
        # backend: "wechatauto"（本地微信数据库轮询，参考 WX机器人.bat）
        #          "onebot"（miloto / OneBot 正向 WebSocket 服务端）
        self.chat_wechat_backend = user_config.get("chat_wechat_backend", "wechatauto")
        self.chat_wechat_enabled = user_config.get("chat_wechat_enabled", False)
        self.chat_wechat_port = int(user_config.get("chat_wechat_port", 19777) or 19777)
        self.chat_wechat_whitelist = user_config.get("chat_wechat_whitelist", "")
        self.chat_wechat_group_at = user_config.get("chat_wechat_group_at", True)
        self.chat_wechat_triggers = user_config.get(
            "chat_wechat_triggers", ["@TGAI", "@tgai", "@机器人", "@小助手", "@AI小助手"])
        self.chat_wechat_bot_nicks = user_config.get(
            "chat_wechat_bot_nicks", ["TGAI", "机器人", "小助手"])
        self.chat_wechat_watch_mode = user_config.get("chat_wechat_watch_mode", "all")
        self.chat_wechat_watch_skip = user_config.get("chat_wechat_watch_skip", [])
        self.chat_wechat_reply_private = user_config.get("chat_wechat_reply_private", True)
        self.chat_wechat_reply_max_chars = int(
            user_config.get("chat_wechat_reply_max_chars", 500) or 500)
        self.chat_wechat_owner_ids = user_config.get("chat_wechat_owner_ids", "")
        self.chat_wechat_show_workflow = bool(user_config.get("chat_wechat_show_workflow", True))
        self.chat_wechat_workflow_full = bool(user_config.get("chat_wechat_workflow_full", False))

        # NapCat HTTP 配置
        self.napcat_http_url = user_config.get("napcat_http_url", "http://127.0.0.1:6099")
        self.napcat_access_token = user_config.get("napcat_access_token", "")

        # 调试模式
        self.debug_mode = user_config.get("debug_mode", False)

        # 安全配置：每个工具是否需要确认（默认需要）
        default_confirm_tools = [
            "delete_file", "move_file", "copy_file", "execute_code",
            "click", "type_text", "move_mouse", "install_python_package"
        ]
        self.tool_confirmation = user_config.get("tool_confirmation", {})
        self.browser_safe_mode = user_config.get("browser_safe_mode", True)
        # 确保所有默认工具都有配置
        for tool in default_confirm_tools:
            if tool not in self.tool_confirmation:
                self.tool_confirmation[tool] = True  # 默认开启确认

        # 其他
        self.memory_dir = user_config.get("memory_dir", "./memory")
        self.require_confirmation = user_config.get("require_confirmation", True)  # 可能不再使用，但保留兼容
        self.command_whitelist = user_config.get("command_whitelist")
        # 在AgentConfig类的__init__中添加：
        self.skills_dirs = user_config.get("skills_dirs", ["./skills"])
        self.multi_agent_enabled = user_config.get("multi_agent_enabled", False)
        self.worker_count = user_config.get("worker_count", 2)
        self.tasks_dir = user_config.get("tasks_dir", "./config")
        self.auto_backup_short_term = user_config.get("auto_backup_short_term", False)
        # 人格设置
        self.current_personality = user_config.get("current_personality", "TGAI")
        self.personality_dir = user_config.get("personality_dir", "./AI人格")
        self.fun_mode_enabled = user_config.get("fun_mode_enabled", False)
        self.fun_mode_combined = bool(user_config.get("fun_mode_combined", True))
         # 群聊陪伴模式
        self.group_companion_enabled = user_config.get("group_companion_enabled", False)
        self.group_companion_group_id = user_config.get("group_companion_group_id", "")
        self.group_companion_probability = user_config.get("group_companion_probability", 60)
        self.group_companion_voice = user_config.get("group_companion_voice", False)
        self.main_model_type = user_config.get("main_model_type", "cloud")
        self.sub_model_type = user_config.get("sub_model_type", "cloud")
        self.local_model = user_config.get("local_model", "")
        # ==================== 工具调用协议 ====================
        # auto: 云端模型优先用标准 function calling，端点不支持时自动回退旧 JSON 协议
        # native: 强制标准 function calling（不适合本地 Ollama / 老端点）
        # json: 强制旧的 <final> JSON 文本协议（保守模式，便于排查）
        self.tool_call_mode = str(user_config.get("tool_call_mode", "auto") or "auto").strip().lower()
        # 原生协议下，单个工具结果回传给模型的字符上限（超出截断并注明）
        try:
            self.tool_result_max_chars = int(user_config.get("tool_result_max_chars", 20000))
        except Exception:
            self.tool_result_max_chars = 20000
        # 原生协议下消息总字符预算，超出后自动压缩较早的工具结果，防止上下文爆炸
        # 实际生效值还会被 deepseek_context_window×1.5 进一步收紧（给 tools 定义留余量）
        try:
            self.native_context_budget_chars = int(user_config.get("native_context_budget_chars", 120000))
        except Exception:
            self.native_context_budget_chars = 120000
        # ==== 新增：IoT设备管理配置 ====
        self.iot_config_dir = user_config.get("iot_config_dir", "./device_configs")
        self.iot_mqtt_broker = user_config.get("iot_mqtt_broker", "localhost")
        self.iot_mqtt_port = user_config.get("iot_mqtt_port", 1883)
        self.gui_theme = user_config.get("gui_theme", "darkly")
        self.inspector_enabled = user_config.get("inspector_enabled", False)
        self.inspector_interval = user_config.get("inspector_interval", 3600)
        self.inspector_startup_delay = user_config.get("inspector_startup_delay", 600)
        self.inspector_allow_qq = user_config.get("inspector_allow_qq", False)
        # 新增：浏览器有头/无头模式，默认无头（False=不显示窗口）
        self.browser_headful = user_config.get("browser_headful", False)
        # 新增：是否在聊天框中显示AI思考内容（默认开启）
        self.show_ai_thinking = user_config.get("show_ai_thinking", True)
        # 多Agent模式
        self.multi_agent_enabled = user_config.get("multi_agent_enabled", False)
        self.multi_agent_planner_persona = user_config.get("multi_agent_planner_persona", "TGAI")
        self.multi_agent_worker_persona = user_config.get("multi_agent_worker_persona", "艾依")
        self.multi_agent_reviewer_persona = user_config.get("multi_agent_reviewer_persona", "塔戈")

        # ==================== AI 图片生成配置 ====================
        # 默认提供商: openai / volcengine(字节豆包) / dashscope(阿里通义万相) / custom
        self.image_gen_provider = user_config.get("image_gen_provider", "openai")
        self.image_gen_api_key = user_config.get("image_gen_api_key", "")
        self.image_gen_base_url = user_config.get("image_gen_base_url", "")
        self.image_gen_model = user_config.get("image_gen_model", "")
        self.image_gen_size = user_config.get("image_gen_size", "1024x1024")
        self.image_gen_quality = user_config.get("image_gen_quality", "standard")
        # ==================== AI 视频生成 TTS 配置 ====================
        self.video_tts_provider = user_config.get("video_tts_provider", "edge_tts")
        self.video_tts_api_key = user_config.get("video_tts_api_key", "")
        self.video_tts_base_url = user_config.get("video_tts_base_url", "")
        self.video_tts_model = user_config.get("video_tts_model", "")
        self.video_tts_voice = user_config.get("video_tts_voice", "")
        # ==================== 深度思考配置 ====================
        # 用户确认当前模型是否支持深度思考（reasoning/thinking）
        self.model_supports_thinking = user_config.get("model_supports_thinking", False)
        self.deepseek_thinking_enabled = bool(
            user_config.get("deepseek_thinking_enabled", False) and self.model_supports_thinking
        )
        self.deepseek_reasoning_effort = user_config.get("deepseek_reasoning_effort", "high")
        self.deepseek_context_window = user_config.get("deepseek_context_window", 65536)
        # ==================== 手机桥接配置 ====================
        self.bridge_api_key = user_config.get("bridge_api_key", "")
        self.bridge_code = user_config.get("bridge_code", "")
        # ==================== 费用统计配置 ====================
        # 货币单位：CNY 人民币 / USD 美元（统计显示与单价均按此单位）
        self.cost_currency = user_config.get("cost_currency", "CNY")
        # 价格单位：货币 / 百万 token（缓存命中按输入价折扣计）
        # 默认值按 deepseek-v4-flash 官方价：输入 ¥1、输出 ¥2、缓存命中 ¥0.02（可改）
        self.cost_input_per_m = float(user_config.get("cost_input_per_m", 1.0))
        self.cost_output_per_m = float(user_config.get("cost_output_per_m", 2.0))
        self.cost_cache_per_m = float(user_config.get("cost_cache_per_m", 0.02))
        # 历史累计总消费（按货币单位累加），每次任务结束后累加
        self.total_cost_usd = float(user_config.get("total_cost_usd", 0.0))
config = AgentConfig()

# 版本号统一管理
banben = "V0.2.6"
