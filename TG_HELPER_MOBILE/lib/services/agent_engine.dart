import 'dart:async';
import 'dart:convert';

import 'package:flutter/services.dart' show rootBundle;

import '../app_config.dart';
import '../services/llm_service.dart';
import '../services/memory_store.dart';
import '../services/native_bridge.dart';
import '../tools/tool_registry.dart';

/// Agent 回调接口（供 UI 实时展示思考/消息/工具结果）
class AgentCallbacks {
  void Function(String thinking)? onThinking;
  void Function(String message)? onMessage;
  void Function(String tool, String result)? onToolResult;
  void Function(String finalMessage)? onFinish;
  void Function(String error)? onError;
  void Function(String status)? onStatus; // 执行状态（用于悬浮胶囊显示）
  Future<void> Function(String tool)? onUiAction; // 首次执行"操作手机界面"类工具（可等待：等 UI 显示胶囊+启动前台服务保活后再执行工具）
}

/// 需要退后台+悬浮窗的"操作手机界面"类工具
/// 信息类工具（设备信息/传感器/电池/记忆/网页搜索等）不在此列，不触发退后台
const _uiActionTools = <String>{
  'ui_click',
  'ui_long_press',
  'ui_swipe',
  'ui_scroll',
  'ui_input',
  'ui_global_action',
  'ui_open_app',
  'ui_system_setting',
  'ui_ocr_click',
  'open_url',
};

/// 手机端 Agent 引擎
/// 复用电脑版的纯文本工具协议：模型输出 <think>...</think><final>{JSON}</final>
/// 因此任何纯文本模型都能驱动手机控制（点击/滑动/输入/传感器/摄像头等）
class AgentEngine {
  final ToolRegistry tools;
  final AgentCallbacks callbacks;
  bool _running = false;
  bool _stopRequested = false;

  String? _personaPrompt;
  bool _uiActionTriggered = false;
  int _silentActionCount = 0; // 连续"无可见说明就调操作类工具"的次数

  AgentEngine({required this.tools, required this.callbacks});

  bool get isRunning => _running;

  void stop() => _stopRequested = true;

  /// 加载人格提示词
  Future<void> loadPersonaPrompt(String personaName) async {
    try {
      _personaPrompt = await rootBundle.loadString('assets/personas/$personaName.txt');
    } catch (e) {
      _personaPrompt = null;
    }
  }

  /// 构建系统提示词（工具说明 + 协议规则）
  Future<String> _buildSystemPrompt(String userInput) async {
    final persona = _personaPrompt ??
        '你是一个全能AI助手，名为TGAI，是用户的私人助手，运行在用户的手机上。';

    final buffer = StringBuffer();
    buffer.writeln(persona);
    buffer.writeln('''
你目前运行在 Android 手机/平板上。你的任务是通过调用手机端工具帮助用户。

【思考模式 - 必须严格遵守】
1. 每次回复前，先在 <think>...</think> 标签中写出你的完整思考过程。
2. 思考完成后，在 <final>...</final> 标签中输出最终内容。
3. <final> 标签内部必须是纯 JSON 对象（不含代码块标记）。
4. 绝对禁止在 <final> 之外输出任何分析、解释、废话。

【环境感知 - 重要】
- 每次调用你都会收到【当前手机状态】快照：设备信息（品牌/型号/系统/CPU/内存/存储/电池电量与健康度/网络等）、当前前台应用、屏幕控件树（含坐标）、可打开的应用列表、后台运行应用。
- 这是当前屏幕的最新状态。操作屏幕时直接用其中的控件名称（文本/描述）调用 ui_click(text=名称) / ui_long_press(text=名称) 等工具，无需先 ui_dump。
- 【重要】你只需要传控件名称！系统会自动从控件树找到该控件、算出中心坐标、模拟真实触摸点击（100% 可靠）。你不需要也不允许自己计算或传坐标。
- 每次工具执行后屏幕都会变化，系统会在下一次调用时自动更新【当前手机状态】。
- 如果【当前手机状态】中屏幕控件树为空或报错（无障碍受限/自绘界面），再调用 ui_dump 或 ui_ocr 获取。
- 你已经做过的操作会以「[工具 xxx 结果]」的形式保留在对话中，务必记住自己上一步做了什么，不要重复执行。
- 用户询问手机信息（型号/配置/电量/存储等）时，直接引用【设备信息】中的数据回答。

【操作手机的流程 - 铁律】
0. 【重要】纯信息咨询类任务（问候、提问、查资料、查看手机信息/电量/存储等）不需要操作手机，直接回答即可，不要调用 ui_click / ui_open_app 等操作工具。
1. 当需要操作手机界面时，先调用 ui_dump 获取当前屏幕的控件树（含控件名称与坐标），了解屏幕布局。
2. 然后根据控件名称调用 ui_click(text=名称) / ui_input(text=...) / ui_swipe(direction=方向) 等工具执行操作。控件树里的坐标只是系统内部计算用的，你不需要传坐标。
【点击失败处理】ui_click(text=名称) 会自动定位控件中心坐标并模拟真实触摸点击（最可靠）。如果返回"未找到控件"，可能是文字在动态变化或控件无文字，改用 ui_ocr 识别坐标后 ui_click(x=,y=) 兜底。

【手势操作（全部自动模拟真实触摸；首选控件名称，坐标一律由系统自动计算）】
- ui_click(text=控件名称) → 短按/单击：点按钮、选项、图标（最常用）。如 ui_click(text="登录")
- ui_long_press(text=控件名称, duration=毫秒) → 长按：呼出菜单、删除应用图标、长按复制等（默认 800ms，可加长如 1500）
- ui_swipe(direction=up/down/left/right) → 滑动/翻页/下拉刷新（系统自动算坐标）；只有精确拖拽图标、解锁图案时才用 ui_swipe(x1,y1,x2,y2)
- ui_scroll(direction=down/up) → 滚动页面：查看列表/网页更多内容
- ui_input(text=要输入的内容) → 输入文字：系统自动找输入框→聚焦→输入，无需先点击输入框。如 ui_input(text="猫咪")
- ui_ocr_click(text=屏幕上的文字) → 一键识别+点击：屏幕上没有控件树但能看到文字时（相机拍照按钮等），系统自动截图→OCR→定位→点击。如 ui_ocr_click(text="拍照")
选择原则：单击用 ui_click；需要长按才有反应的用 ui_long_press；屏幕滑动类操作用 ui_swipe；仅需翻列表用 ui_scroll。
3. 操作后如需要确认结果，可再次 ui_dump 查看界面变化。
4. 如果界面滚动才能看到更多内容，用 ui_scroll 或 ui_swipe(direction=...) 滑动。
5. 打开应用：先用 ui_app_list 查看手机上已安装应用的「名称 | 包名」列表（如"哔哩哔哩 | com.bilibili.app.blue"），再调用 ui_open_app(package_name=应用名称或包名) 打开。注意：直接传应用的中文名/英文名即可，如 ui_open_app(package_name="哔哩哔哩")。
6. 系统指令：调整手机设置用 ui_system_setting(setting=wifi/bluetooth/display/...) 打开对应系统设置页。
7. 搜索信息用 web_search；打开网页用 open_url。
8. 用户要求记住的事情用 memory_add 记录。
9. 【重要】如果 ui_dump 返回的内容很少或为空（例如游戏、视频、自绘 Canvas 界面没有可访问控件），用 ui_ocr_click(text=屏幕上的文字) 一键识别+点击（系统自动截图→OCR→定位→点击）。例如相机拍照按钮无控件树时：ui_ocr_click(text="拍照")。需要查看屏幕文字内容时用 ui_ocr。
10. 【桌面快捷方式】需要打开桌面上的应用时：先 ui_global_action(action=home) 回到桌面，再 ui_dump 获取桌面所有应用图标名称，直接 ui_click(text=图标名称) 点击即可打开，无需包名。桌面图标就是用户最常用的应用。
11. 【系统硬件操作】调亮度/自动亮度/手电筒/音量/静音/拨号/蓝牙/WiFi/快捷设置面板等，直接用 sys_action(action=..., value=...) 执行（类似电脑 CMD 指令），不需要操作屏幕界面，不会进入悬浮窗模式。注意：蓝牙/WiFi 在部分系统版本会弹系统确认框；调亮度若提示缺权限，引导用户去系统设置授权「修改系统设置」。
12. 【趣味功能】sys_action 还支持：vibrate 震动（light轻/normal普通/strong强/heavy最强/click点击/double双击/tick滴答/sos摩斯码/自定义波形"100,50,200"）、tone 提示音（ding/ok/error/beep）、flash 闪光灯灯语（on/off/sos）。用户要求"震动一下""闪灯求救"等时使用。

【设备信息自动注入】
- 当前屏幕状态、前台应用等信息，在需要时用 ui_foreground_app / ui_dump 自行获取。
- 传感器数据用 sensor_all / sensor_get。
- 拍照用 camera_photo，截图用 ui_screenshot，然后可调用 analyze_image 分析图片内容（若配置了多模态）。

【电脑协作】
- 电脑有手机没有的能力（文件处理、浏览器、办公文档、代码开发等）。
- 当任务需要电脑完成时，用 pc_task 委派给电脑 TG AI，或 pc_connect 测试连接。

【IoT 控制】
- 控制智能家居用 iot_list 查看设备，iot_control 发送指令（on/off 或预设指令）。

【输出格式 - 铁律 - 最高优先级】
⚠️ 你必须、一定、绝对要严格按照以下格式输出，任何偏差都会导致程序崩溃：

【工具调用克制 - 最高优先级铁律】
- 当用户只是打招呼、闲聊、提问、查资料、询问手机信息时，直接回复即可，【绝对禁止】调用任何工具（包括 ui_dump、ui_app_list、web_search、memory_list 等）。
- 只有用户【明确要求】你操作手机（点击/滑动/输入/打开应用）、执行任务、搜索信息、记录记忆时，才调用对应工具。
- 不确定用户意图时，直接问用户，不要乱调用工具。
- 每执行一个工具前，message 字段必须写一句让用户看到的话（如"好的，正在打开相机…"），绝对不能让 message 为空。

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

✅ 必须遵守：
1. 每次回复都必须包含<think>...</think>和<final>...</final>
2. <think>内只写纯文本思考过程，不要写代码、不要写JSON
3. <final>内必须是合法的JSON对象
4. 如果不需要调用工具，action和action_input字段可以省略

【重要！长内容规则】
生成超过500字符的内容时，绝对不要放在 message 字段！使用 file_write 写入文件。

【重复执行保护】
绝对不能连续3次执行完全相同的工具+参数！如果前一次失败，请修改参数或换工具。

【JSON 示例】
<think>用户需要查看屏幕，我先获取控件树。</think>
<final>{"thought": "需要了解屏幕", "message": "让我看看当前屏幕…", "action": "ui_dump", "action_input": {}}</final>

<think>已找到按钮，点击它。</think>
<final>{"thought": "找到目标控件", "message": "好的，我帮你点击", "action": "ui_click", "action_input": {"text": "登录"}}</final>

<think>任务完成。</think>
<final>{"thought": "任务完成", "message": "已完成！", "finish": true}</final>
''');
    // 抽屉式工具提示词：核心工具常驻完整说明，其他工具按需检索（与电脑版 tool_prompts 机制一致）
    buffer.writeln(tools.buildCoreToolGuide());
    buffer.writeln(tools.buildToolCatalog());
    buffer.writeln('''
【按需取工具】
- 上面的【核心工具】已提供完整说明，随时可直接调用（手机操作/系统指令/记忆）。
- 其他工具（传感器/摄像头/语音/剪贴板/文件/图片分析/IoT/电脑协作等）只列出了目录：需要用时先 tool_help(name=工具名) 查询完整参数说明，再调用。
- 不确定有哪些工具时，用 tool_list 查看完整目录。

【完整执行流程示例（从取工具到完成任务）】
例1：用户说"朗读一下这句话：今天天气真好"
<think>用户要语音朗读，工具目录里有 tts_speak(语音朗读文字)，先查它的完整参数再执行。</think>
<final>{"thought":"先查 tts_speak 参数","message":"好的，我来朗读","action":"tool_help","action_input":{"name":"tts_speak"}}</final>
（返回参数说明后，下一轮）
<think>参数已清楚：需要 text。执行朗读。</think>
<final>{"thought":"执行朗读","message":"开始朗读","action":"tts_speak","action_input":{"text":"今天天气真好"}}</final>

例2：用户说"打开哔哩哔哩"
<think>打开应用是核心工具 ui_open_app，直接用，无需查询。</think>
<final>{"thought":"核心工具直接调用","message":"好的，帮你打开","action":"ui_open_app","action_input":{"package_name":"哔哩哔哩"}}</final>

例3：用户说"我的手机存储还够吗"
<think>这是信息查询，不需要操作手机。直接引用【当前手机状态】里的存储数据回答。</think>
<final>{"thought":"无需工具，直接回答","message":"你的内部存储共 xx GB，可用 xx GB...","finish":true}</final>

例4：用户说"帮我把亮度调到 60%，然后打开微信"
<think>调亮度用核心工具 sys_action，打开微信用 ui_open_app，都不需要查参数。</think>
<final>{"thought":"两步操作","message":"好的","action":"sys_action","action_input":{"action":"brightness","value":"60"}}</final>
（执行后下一轮）
<final>{"thought":"继续第二步","message":"亮度已调好，现在打开微信","action":"ui_open_app","action_input":{"package_name":"微信"}}</final>

例5：用户说"看看我家客厅灯能不能打开"
<think>控制 IoT 设备，工具目录里有 iot_list/iot_control。先查 iot_control 参数。</think>
<final>{"thought":"先了解 IoT 工具参数","message":"我先看下设备","action":"tool_help","action_input":{"name":"iot_control"}}</final>
''');
    buffer.writeln('''
【记忆规则】
- 用户的重要偏好、长期信息用 memory_add 记录。
- 你的历史记忆（若有）见上下文中的【长期记忆】部分。
''');
    return buffer.toString();
  }

  /// 构建消息列表：系统提示 + 对话历史 + 手机当前状态 + 用户指令
  /// 每次 LLM 调用都会注入最新的屏幕控件树/应用列表/前后台应用（让纯文本模型感知环境）
  Future<List<Map<String, dynamic>>> _buildMessages(String userInput) async {
    final cfg = AppConfig.instance;
    final systemPrompt = await _buildSystemPrompt(userInput);

    final messages = <Map<String, dynamic>>[];
    messages.add({'role': 'system', 'content': systemPrompt});

    // 对话历史（结构化 user/assistant/system，去掉刚写入的当前指令避免重复）
    // system 为工具调用记录：提高条数让 AI 能看到完整任务链路，避免重复调用工具
    final recent = await MemoryStore.instance.getRecentMessages(cfg.memoryPersona, 40);
    var history = recent;
    if (history.isNotEmpty && history.last['role'] == 'user') {
      history = history.sublist(0, history.length - 1);
    }
    for (final m in history) {
      final role = m['role'] as String? ?? 'user';
      // 保留 assistant / system 角色：system 用于工具调用记录，让 AI 记住用过的工具与结果
      final mapped = role == 'assistant'
          ? 'assistant'
          : (role == 'system' ? 'system' : 'user');
      messages.add({
        'role': mapped,
        'content': m['content'] as String? ?? '',
      });
    }

    // 手机当前状态快照（屏幕控件 + 应用列表 + 前后台应用）
    final env = await _environmentSnapshot();
    messages.add({
      'role': 'user',
      'content': '【当前手机状态】\n$env\n\n【当前用户指令】\n$userInput',
    });
    return messages;
  }

  /// 收集手机当前状态：设备信息 + 屏幕控件树 + 前台应用 + 应用列表 + 后台应用
  Future<String> _environmentSnapshot() async {
    final sb = StringBuffer();
    try {
      // 设备信息（品牌/型号/CPU/内存/存储/电池健康/网络等）
      final device = await NativeBridge.getDeviceInfo();
      if (device.isNotEmpty && !device.startsWith('ERROR')) {
        sb.writeln('- 设备信息: ${_truncate(device, 1500)}');
      }

      final fg = await NativeBridge.getForegroundApp();
      sb.writeln(
          '- 前台应用: ${fg == 'unknown' ? '未知（可能未开启无障碍服务）' : fg}');

      final dump = await NativeBridge.dumpUiTree();
      if (dump.startsWith('ERROR')) {
        sb.writeln('- 屏幕控件树: $dump');
      } else {
        sb.writeln('- 当前屏幕控件树（含坐标，点击用 ui_click）:');
        sb.writeln(_truncate(dump, 4500));
      }

      final apps = await NativeBridge.getAppList();
      if (apps.isNotEmpty) {
        sb.writeln('- 可打开的应用（前 30 个，完整列表用 ui_app_list）:');
        sb.writeln(apps.take(30).join('；'));
      }

      final running = await NativeBridge.getRunningApps();
      if (running.isNotEmpty) {
        sb.writeln('- 后台运行应用: ${running.take(10).join('、')}');
      }
    } catch (e) {
      sb.writeln('- 环境采集异常: $e');
    }
    return sb.toString();
  }

  /// 运行一轮完整任务
  Future<void> run(String userInput) async {
    if (_running) {
      callbacks.onError?.call('已有任务正在执行，请稍候');
      return;
    }
    _running = true;
    _stopRequested = false;
    _uiActionTriggered = false;

    final cfg = AppConfig.instance;
    await MemoryStore.instance.addMessage(
      persona: cfg.memoryPersona,
      role: 'user',
      content: userInput,
    );

    const maxIterations = 20;
    String? lastAction;
    Map<String, dynamic>? lastActionInput;
    var repeatCount = 0;
    var parseRetryCount = 0;
    // 本轮已执行的工具轨迹（让模型记住"自己上一步做了什么"）
    final toolTrail = <Map<String, dynamic>>[];

    try {
      callbacks.onStatus?.call('AI 正在思考');
      for (var iteration = 0; iteration < maxIterations; iteration++) {
        if (_stopRequested) {
          callbacks.onMessage?.call('（已停止）');
          break;
        }

        // 每次调用都刷新手机环境状态 + 携带工具轨迹（流式输出）
        final messages = await _buildMessages(userInput);
        final llmMessages = [...messages, ...toolTrail];
        final streamBuf = StringBuffer();
        var lastStreamThink = '';
        var lastStreamMsg = '';
        DateTime? lastPush;
        void pushStream() {
          final now = DateTime.now();
          if (lastPush != null &&
              now.difference(lastPush!) < const Duration(milliseconds: 50)) {
            return;
          }
          lastPush = now;
          final parsed = _extractStreamThinkFinal(streamBuf.toString());
          if (parsed.think.isNotEmpty && parsed.think != lastStreamThink) {
            lastStreamThink = parsed.think;
            callbacks.onThinking?.call(parsed.think);
            callbacks.onStatus?.call('AI 正在思考');
          }
          final streamMsg = _extractStreamMessage(parsed.finalContent);
          if (streamMsg.isNotEmpty && streamMsg != lastStreamMsg) {
            lastStreamMsg = streamMsg;
            callbacks.onMessage?.call(streamMsg);
          }
        }
        final raw = await LLMService.chatStream(
          llmMessages,
          thinking: cfg.thinkingEnabled,
          reasoningEffort: cfg.reasoningEffort,
          onDelta: (delta) {
            streamBuf.write(delta);
            pushStream();
          },
        );
        pushStream(); // 流式结束后补一次，避免末尾内容被节流吞掉

        if (_stopRequested) break;

        // 解析 <think>/<final>
        final parsed = _extractThinkFinal(raw);
        if (parsed.think.isNotEmpty) {
          callbacks.onThinking?.call(parsed.think);
          callbacks.onStatus?.call('AI 正在思考');
        }

        final jsonStr = _extractJson(parsed.finalContent);
        Map<String, dynamic> aiResponse;
        try {
          final decoded = jsonDecode(jsonStr);
          if (decoded is List) {
            final first = decoded.isNotEmpty ? decoded.first : null;
            aiResponse = first is Map
                ? Map<String, dynamic>.from(first)
                : {'finish': true, 'message': jsonStr};
          } else if (decoded is Map) {
            aiResponse = Map<String, dynamic>.from(decoded);
          } else {
            aiResponse = {'finish': true, 'message': jsonStr};
          }
          parseRetryCount = 0; // 解析成功则清零，仅连续失败才累计
        } catch (e) {
          // 解析失败不直接中断：把格式错误反馈给 AI 让它修正重试（最多 2 次，仅连续失败累计）
          if (parseRetryCount >= 2) {
            callbacks.onError?.call('AI 返回格式多次无法解析，已停止。请重试');
            break;
          }
          parseRetryCount++;
          toolTrail.add({
            'role': 'user',
            'content': '[系统] 你上一条 <final> 输出不是合法 JSON，解析失败：$e。'
                '请严格按协议重新输出完整 JSON（不要多余逗号、不要注释、'
                '不要 markdown 代码块标记、不要省略或篡改字段）。',
          });
          callbacks.onMessage?.call('AI 输出格式有误，正在让其修正…');
          continue;
        }

        final message = aiResponse['message']?.toString() ?? '';
        if (message.isNotEmpty) {
          callbacks.onMessage?.call(message);
        }

        if (aiResponse['finish'] == true || aiResponse['finish'] == 'true') {
          await MemoryStore.instance.addMessage(
            persona: cfg.memoryPersona,
            role: 'assistant',
            content: message,
          );
          // 任务完成：若本次执行过"操作手机界面"类工具（已退后台+悬浮窗），把 TG HELPER 拉回前台
          if (_uiActionTriggered) {
            await NativeBridge.bringToFront();
          }
          callbacks.onFinish?.call(message);
          break;
        }

        final action = aiResponse['action']?.toString();
        final actionInput = (aiResponse['action_input'] as Map?)?.cast<String, dynamic>() ?? {};

        if (action == null || action.isEmpty) {
          callbacks.onError?.call('AI 未返回有效动作');
          break;
        }

        // 拦截"静默工具调用"：AI 要执行操作类工具但没给用户任何可见说明
        // （如纯聊天时误调用 ui_click）→ 不执行、不退后台，强制 AI 先写一句说明
        if (_uiActionTools.contains(action) &&
            message.isEmpty &&
            _silentActionCount < 2) {
          _silentActionCount++;
          toolTrail.add({
            'role': 'user',
            'content': '[系统] 你刚才要执行 $action，但没有给用户任何可见说明，'
                '已拦截。请在 message 中用一句话告诉用户你要做什么'
                '（如"好的，正在打开相机…"），然后再调用工具。',
          });
          continue;
        }
        // 兜底：AI 要执行工具但没输出可见文字时，先补一条消息，避免"无提示就退后台"
        if (message.isEmpty) {
          final tip = '正在执行 $action…';
          callbacks.onMessage?.call(tip);
        }

        // 重复执行保护（连续相同工具+相同参数才判定，不同参数不算重复）
        final normalizedInput = jsonEncode(actionInput);
        if (action == lastAction && normalizedInput == jsonEncode(lastActionInput)) {
          repeatCount++;
          if (repeatCount >= 3) {
            callbacks.onError?.call('检测到重复执行 $action，已自动停止');
            break;
          }
          // 警告写入轨迹（否则 AI 看不到警告，下轮还会重复）→ 让 AI 调整策略
          toolTrail.add({
            'role': 'user',
            'content': '[系统] 你刚刚执行过完全相同的 $action（参数 $normalizedInput）。'
                '请停止重复调用：改用不同参数或换一个工具，或者直接输出最终结果结束任务。',
          });
          callbacks.onMessage?.call('警告：不要重复执行 $action，请调整策略');
          continue;
        } else {
          repeatCount = 0;
        }
        lastAction = action;
        lastActionInput = actionInput;

        // 操作类工具必须有无障碍服务：未开启则拦截（不执行、不触发退后台），让 AI 提示用户
        final needsA11y = _uiActionTools.contains(action) && action != 'open_url';
        if (needsA11y) {
          final a11yOn = await NativeBridge.getAccessibilityStatus();
          if (!a11yOn) {
            toolTrail.add({
              'role': 'user',
              'content': '[系统] 无障碍服务未开启，无法执行 $action。'
                  '请用 message 明确告知用户：需要先在手机「系统设置-无障碍」中开启 TG HELPER 的辅助功能，'
                  '开启后再让我执行任务。然后结束任务。',
            });
            continue;
          }
        }

        // 执行工具
        callbacks.onToolResult?.call(action, '');
        callbacks.onStatus?.call('正在执行 $action');
        // 首次执行"操作手机界面"类工具 → 先等待 UI 进入悬浮窗模式（显示胶囊 + 启动前台服务保活）
        // 避免前台服务还没就绪就执行工具导致退后台后进程被系统回收
        if (_uiActionTools.contains(action) && !_uiActionTriggered) {
          _uiActionTriggered = true;
          final cb = callbacks.onUiAction;
          if (cb != null) {
            await cb(action);
          }
        }
        final result = await tools.execute(action, actionInput);

        // 工具结果写入轨迹（作为独立消息携带给后续迭代）
        toolTrail.add({
          'role': 'user',
          'content': '[工具 $action 结果]\n${_truncate(result, 6000)}',
        });
        // 工具调用记录持久化到对话记忆（system 角色）：让 AI 跨会话也知道
        // 自己用过哪些工具、得到什么结果，避免重复执行同一工具
        await MemoryStore.instance.addMessage(
          persona: cfg.memoryPersona,
          role: 'system',
          content: '[工具 $action 调用] ${_truncate(result, 1000)}',
        );
        callbacks.onToolResult?.call(action, _truncate(result, 1000));
      }
    } catch (e) {
      callbacks.onError?.call('执行出错: $e');
    } finally {
      _running = false;
    }
  }

  /// 截断工具结果，防止上下文爆炸
  String _truncate(String s, int max) {
    if (s.length <= max) return s;
    return '${s.substring(0, max)}\n...(已截断)';
  }

  /// 提取 <think> 与 <final>
  ({String think, String finalContent}) _extractThinkFinal(String text) {
    var think = '';
    var finalContent = text;
    final thinkMatch = RegExp(r'<think>([\s\S]*?)</think>').firstMatch(text);
    if (thinkMatch != null) {
      think = thinkMatch.group(1)!.trim();
    }
    final finalMatch = RegExp(r'<final>([\s\S]*?)</final>').firstMatch(text);
    if (finalMatch != null) {
      finalContent = finalMatch.group(1)!.trim();
    } else if (thinkMatch != null) {
      // 有 think 无 final，尝试提取 JSON
      final jsonMatch = RegExp(r'\{[\s\S]*?\}').firstMatch(text);
      if (jsonMatch != null) finalContent = jsonMatch.group(0)!.trim();
    }
    return (think: think, finalContent: finalContent);
  }

  /// 流式解析：<think>/<final> 标签未闭合时也提取（用于打字机效果）
  ({String think, String finalContent}) _extractStreamThinkFinal(String text) {
    var think = '';
    var finalContent = '';
    final thinkOpen = text.indexOf('<think>');
    if (thinkOpen >= 0) {
      final start = thinkOpen + '<think>'.length;
      final thinkClose = text.indexOf('</think>', start);
      think = (thinkClose > thinkOpen
              ? text.substring(start, thinkClose)
              : text.substring(start))
          .trim();
    }
    final finalOpen = text.indexOf('<final>');
    if (finalOpen >= 0) {
      finalContent = text.substring(finalOpen + '<final>'.length);
    }
    return (think: think, finalContent: finalContent);
  }

  /// 流式提取 <final> JSON 里的 message 字段（未闭合时返回前缀）
  String _extractStreamMessage(String finalContent) {
    final closed =
        RegExp(r'"message"\s*:\s*"((?:[^"\\]|\\.)*)"').firstMatch(finalContent);
    if (closed != null) {
      return _decodeJsonString(closed.group(1)!);
    }
    final pre = RegExp(r'"message"\s*:\s*"').firstMatch(finalContent);
    if (pre != null) {
      var raw = finalContent.substring(pre.end);
      // 关键：未闭合时截断到 JSON 结构分隔符（", 或 "}），
      // 避免把后续字段碎片（如 ", "action": ...）混入 message 导致消息重复
      final cutComma = raw.indexOf('",');
      final cutBrace = raw.indexOf('"}');
      final cut = cutComma >= 0 ? cutComma : cutBrace;
      if (cut >= 0) raw = raw.substring(0, cut);
      // 关键：丢弃末尾半截转义序列（孤 `\`）——流式 chunk 边界可能切在
      // `\` 与 `n` 之间（如 `\n` 转义分属两帧），若保留孤 `\` 则解码后与
      // 闭合后的完整文本字符不一致 → chat_screen 前缀合并失败 → 双气泡
      while (raw.isNotEmpty && raw.endsWith('\\')) {
        raw = raw.substring(0, raw.length - 1);
      }
      return _decodeJsonString(raw);
    }
    return '';
  }

  /// JSON 字符串解码（单次扫描，与 jsonDecode 语义一致，无顺序性 bug）
  /// 关键：必须与 jsonDecode 解码结果完全一致，否则流式截断文本与完整文本
  /// 字符不同 → chat_screen 合并失败 → 出现"原始文本 + md 渲染"双气泡。
  String _decodeJsonString(String s) {
    return s.replaceAllMapped(
      RegExp(r'\\(.)'),
      (m) {
        final c = m.group(1)!;
        switch (c) {
          case 'n':
            return '\n';
          case 'r':
            return '\r';
          case 't':
            return '\t';
          case '"':
            return '"';
          case '\\':
            return '\\';
          case '/':
            return '/';
          default:
            return m.group(0)!; // 未知转义保持原样
        }
      },
    );
  }

  /// 提取 JSON（支持 ```json 代码块 与 花括号匹配）
  /// 关键：花括号配对必须跳过字符串内的 { }（含转义引号），
  /// 否则 message 里出现花括号（如「支持 {变量} 语法」）会导致 depth 错乱、提取失败
  String _extractJson(String text) {
    var cleaned = text.trim();
    if (cleaned.startsWith('\uFEFF')) cleaned = cleaned.substring(1);
    // 代码块
    final block = RegExp(r'```(?:json)?\s*([\s\S]*?)\s*```').firstMatch(cleaned);
    if (block != null) return block.group(1)!.trim();
    // 花括号匹配（跳过字符串内容，正确处理转义引号）
    var start = -1;
    var depth = 0;
    var inString = false;
    var escaped = false;
    for (var i = 0; i < cleaned.length; i++) {
      final ch = cleaned[i];
      if (inString) {
        if (escaped) {
          escaped = false;
        } else if (ch == '\\') {
          escaped = true;
        } else if (ch == '"') {
          inString = false;
        }
        continue;
      }
      if (ch == '"') {
        inString = true;
        continue;
      }
      if (ch == '{') {
        if (depth == 0) start = i;
        depth++;
      } else if (ch == '}') {
        depth--;
        if (depth == 0 && start != -1) {
          return cleaned.substring(start, i + 1).trim();
        }
      }
    }
    // 宽松提取：未闭合时尝试提取 action/message 关键字段
    final actionMatch = RegExp(r'"action"\s*:\s*"([^"]+)"').firstMatch(cleaned);
    if (actionMatch != null) {
      return '{"action": "${actionMatch.group(1)}", "message": "检测到不完整JSON，已尝试提取action"}';
    }
    return cleaned;
  }
}