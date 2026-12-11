import 'dart:convert';
import 'dart:io';

import 'package:path/path.dart' as p;
import 'package:path_provider/path_provider.dart';

import '../app_config.dart';
import '../services/iot_service.dart';
import '../services/llm_service.dart';
import '../services/memory_store.dart';
import '../services/native_bridge.dart';
import '../services/pc_bridge.dart';
import 'tool_registry.dart';

/// 注册全部移动端工具
ToolRegistry buildMobileToolRegistry() {
  final registry = ToolRegistry();

  // ==================== UI 自动化 ====================
  registry.register(
    const ToolDef(
      name: 'ui_dump',
      description: '获取当前手机界面的控件树（包含每个控件的文本、类型、屏幕坐标）。操作手机前必须先调用此工具了解屏幕布局',
    ),
    (args) => NativeBridge.dumpUiTree(),
  );

  registry.register(
    const ToolDef(
      name: 'ui_click',
      description: '短按（单击）控件。只需传 text（ui_dump 控件树中的控件文字或描述，如"登录"、"拍照"），系统会自动找到该控件中心坐标并模拟真实触摸点击，100% 可靠（相机拍照等自绘按钮也能点）。x/y 坐标仅在 OCR/无文字界面兜底使用',
      params: [
        ToolParam(name: 'text', type: 'string', description: '控件上的文字或描述（从 ui_dump 中查看，首选方式）'),
        ToolParam(name: 'x', type: 'int', description: 'X 坐标（兜底，仅 OCR 识别等无控件文字时用）'),
        ToolParam(name: 'y', type: 'int', description: 'Y 坐标（兜底）'),
        ToolParam(name: 'exact', type: 'bool', description: '是否精确匹配文本（默认模糊匹配）'),
      ],
    ),
    (args) => NativeBridge.click(
      text: args['text'] as String?,
      x: args['x'] as int?,
      y: args['y'] as int?,
      exact: args['exact'] == true,
    ),
  );

  registry.register(
    const ToolDef(
      name: 'ui_long_press',
      description: '长按控件（呼出菜单、长按复制、删除图标等）。只需传 text 控件名称，系统自动找中心坐标长按；x/y 兜底',
      params: [
        ToolParam(name: 'text', type: 'string', description: '控件上的文字或描述（从 ui_dump 中查看，首选方式）'),
        ToolParam(name: 'x', type: 'int', description: 'X 坐标（兜底）'),
        ToolParam(name: 'y', type: 'int', description: 'Y 坐标（兜底）'),
        ToolParam(name: 'duration', type: 'int', description: '长按时长毫秒（默认800，可加长如1500）'),
      ],
    ),
    (args) => NativeBridge.longPress(
      text: args['text'] as String?,
      x: args['x'] as int?,
      y: args['y'] as int?,
      duration: args['duration'] as int? ?? 800,
    ),
  );

  registry.register(
    const ToolDef(
      name: 'ui_swipe',
      description: '滑动屏幕（翻页、下拉刷新、滑动列表）。只需传 direction 方向（up上/down下/left左/right右），系统自动计算起止坐标；也可用 x1,y1,x2,y2 自定义精确滑动（拖拽图标、解锁图案）',
      params: [
        ToolParam(name: 'direction', type: 'string', description: '滑动方向：up / down / left / right（首选，系统自动算坐标）'),
        ToolParam(name: 'x1', type: 'int', description: '起点 X（自定义滑动时用）'),
        ToolParam(name: 'y1', type: 'int', description: '起点 Y'),
        ToolParam(name: 'x2', type: 'int', description: '终点 X'),
        ToolParam(name: 'y2', type: 'int', description: '终点 Y'),
        ToolParam(name: 'duration', type: 'int', description: '滑动时长毫秒（默认300）'),
      ],
    ),
    (args) => NativeBridge.swipe(
      direction: args['direction'] as String?,
      x1: args['x1'] as int?,
      y1: args['y1'] as int?,
      x2: args['x2'] as int?,
      y2: args['y2'] as int?,
      duration: args['duration'] as int? ?? 300,
    ),
  );

  registry.register(
    const ToolDef(
      name: 'ui_scroll',
      description: '滚动当前页面（用于查看列表更多内容）',
      params: [
        ToolParam(name: 'direction', type: 'string', description: '方向：down(向下滚动) / up(向上滚动)', required: true),
      ],
    ),
    (args) => NativeBridge.scroll(args['direction'] as String? ?? 'down'),
  );

  registry.register(
    const ToolDef(
      name: 'ui_input',
      description: '输入文字到输入框。系统自动找输入框→聚焦→输入，无需先点击输入框。如 ui_input(text="猫咪") 直接输入；多个输入框时可用 target 指定（如 ui_input(text="猫咪", target="搜索")）',
      params: [
        ToolParam(name: 'text', type: 'string', description: '要输入的文字', required: true),
        ToolParam(name: 'target', type: 'string', description: '输入框的控件名称（可选，页面有多个输入框时指定）'),
      ],
    ),
    (args) => NativeBridge.inputText(
      args['text'] as String? ?? '',
      target: args['target'] as String?,
    ),
  );

  registry.register(
    const ToolDef(
      name: 'ui_global_action',
      description: '执行系统级操作',
      params: [
        ToolParam(name: 'action', type: 'string', description: 'back(返回) / home(回桌面) / recents(最近任务) / notifications(通知栏)', required: true),
      ],
    ),
    (args) => NativeBridge.globalAction(args['action'] as String? ?? 'back'),
  );

  registry.register(
    const ToolDef(
      name: 'ui_foreground_app',
      description: '获取当前前台运行的应用（包名）',
    ),
    (args) async {
      final app = await NativeBridge.getForegroundApp();
      return app == 'unknown' ? '无法确定前台应用' : '当前前台应用: $app';
    },
  );

  registry.register(
    const ToolDef(
      name: 'ui_open_app',
      description: '打开手机上的应用。支持传应用名称（如"哔哩哔哩"、"bilibili"、"微信"）或包名（如 com.bilibili.app.blue）',
      params: [
        ToolParam(name: 'package_name', type: 'string', description: '应用名称或包名（用 ui_app_list 查看手机上的应用名称）', required: true),
      ],
    ),
    (args) => NativeBridge.openApp(args['package_name'] as String? ?? args['packageName'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'ui_app_list',
      description: '列出手机上所有可打开的应用（格式：应用名称 | 包名）。AI 应先用此工具了解手机上装了哪些应用，再调用 ui_open_app 按名称打开',
    ),
    (args) async {
      final list = await NativeBridge.getAppList();
      if (list.isEmpty) return '未获取到应用列表';
      return '【可打开的应用】（名称 | 包名）\n${list.take(200).join('\n')}';
    },
  );

  registry.register(
    const ToolDef(
      name: 'ui_system_setting',
      description: '打开手机系统设置页（系统指令）',
      params: [
        ToolParam(name: 'setting', type: 'string', description: 'wifi / bluetooth / display(显示亮度) / sound(声音) / battery(电池) / apps(应用管理) / security(安全) / location(定位) / language(语言输入法) / accessibility(无障碍) / about(关于手机) / notifications(通知)', required: true),
      ],
    ),
    (args) => NativeBridge.openSystemSetting(args['setting'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'sys_action',
      description: '直接执行手机系统/硬件/趣味操作（类似电脑CMD指令，不需要操作屏幕界面，不进入悬浮窗模式）。亮度调节和自动亮度需要先在系统设置授权「修改系统设置」权限',
      params: [
        ToolParam(name: 'action', type: 'string', description: 'brightness(调亮度0-100) / auto_brightness(自动亮度on/off) / torch(手电筒on/off) / volume(音量up/down/mute/0-100) / ring(铃声normal/silent/vibrate) / call(拨号) / bluetooth(蓝牙on/off) / wifi(WiFi on/off) / quick_settings(快捷设置面板) / vibrate(震动效果) / tone(提示音) / flash(闪光灯on/off/sos灯语)', required: true),
        ToolParam(name: 'value', type: 'string', description: '动作参数：亮度百分比、on/off、电话号码、震动效果(light/normal/strong/heavy/click/double/tick/sos/波形"100,50,200")、提示音(ding/ok/error/beep)等', required: false),
      ],
    ),
    (args) => NativeBridge.systemAction(
        args['action'] as String? ?? '', args['value'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'ui_screenshot',
      description: '截取当前屏幕（返回截图路径，可配合 analyze_image 分析）',
    ),
    (args) async {
      final path = await NativeBridge.takeScreenshot();
      if (path.startsWith('ERROR')) return path;
      return '截图已保存: $path';
    },
  );

  registry.register(
    const ToolDef(
      name: 'ui_ocr',
      description: '截图并用离线OCR识别屏幕上的文字（返回文字及坐标）。用于 ui_dump 拿不到内容的界面：游戏、自绘Canvas、视频画面等',
    ),
    (args) async {
      final result = await NativeBridge.ocrScreenshot();
      if (result.startsWith('ERROR') || result.startsWith('INFO')) return result;
      return '【OCR 识别结果（文字 @ 坐标）】\n$result';
    },
  );

  registry.register(
    const ToolDef(
      name: 'ui_ocr_click',
      description: '一键识别屏幕文字并点击（OCR+点击合并）。只需传 text 要点击的文字，系统自动截图→OCR识别→定位坐标→模拟触摸点击。用于 ui_dump 拿不到控件树但屏幕上有文字的场景（相机拍照按钮、游戏按钮等）',
      params: [
        ToolParam(name: 'text', type: 'string', description: '要点击的屏幕文字（如"拍照"、"确定"）', required: true),
      ],
    ),
    (args) => NativeBridge.ocrClick(args['text'] as String? ?? ''),
  );

  // ==================== 传感器 / 设备信息 ====================
  registry.register(
    const ToolDef(
      name: 'sensor_all',
      description: '获取手机所有传感器的当前数据（加速度、陀螺仪、光线、距离、气压、计步等）',
    ),
    (args) async => await NativeBridge.getAllSensors(),
  );

  registry.register(
    const ToolDef(
      name: 'sensor_get',
      description: '获取单个传感器数据',
      params: [
        ToolParam(name: 'name', type: 'string', description: '传感器名称：accelerometer/gyroscope/magnetometer/light/proximity/pressure/step_counter 等', required: true),
      ],
    ),
    (args) => NativeBridge.getSensor(args['name'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'battery_info',
      description: '获取手机电池状态（电量、是否充电）',
    ),
    (args) async => await NativeBridge.getBattery(),
  );

  registry.register(
    const ToolDef(
      name: 'device_info',
      description: '获取手机设备信息（品牌、型号、系统版本、屏幕分辨率、当前时间）',
    ),
    (args) async => await NativeBridge.getDeviceInfo(),
  );

  // ==================== 摄像头 ====================
  registry.register(
    const ToolDef(
      name: 'camera_photo',
      description: '调用手机摄像头拍照（返回照片路径，可配合 analyze_image 分析），需要相机权限',
      params: [
        ToolParam(name: 'front', type: 'bool', description: '是否使用前置摄像头（默认后置）'),
      ],
    ),
    (args) async {
      final path = await NativeBridge.takePhoto(front: args['front'] == true);
      if (path.startsWith('ERROR')) return path;
      return '照片已拍摄: $path';
    },
  );

  // ==================== 语音 ====================
  registry.register(
    const ToolDef(
      name: 'tts_speak',
      description: '用手机扬声器朗读文字（语音播报）',
      params: [
        ToolParam(name: 'text', type: 'string', description: '要朗读的文字', required: true),
      ],
    ),
    (args) => NativeBridge.speak(args['text'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'tts_stop',
      description: '停止朗读',
    ),
    (args) => NativeBridge.stopSpeaking(),
  );

  registry.register(
    const ToolDef(
      name: 'voice_listen',
      description: '开始语音识别（需要麦克风权限），等待用户说话后返回识别文字',
    ),
    (args) => NativeBridge.startListening(),
  );

  // ==================== 剪贴板 ====================
  registry.register(
    const ToolDef(
      name: 'clipboard_get',
      description: '读取剪贴板内容',
    ),
    (args) async {
      final text = await NativeBridge.getClipboard();
      return text.isEmpty ? '剪贴板为空' : '剪贴板内容: $text';
    },
  );

  registry.register(
    const ToolDef(
      name: 'clipboard_set',
      description: '写入剪贴板',
      params: [
        ToolParam(name: 'text', type: 'string', description: '要写入的文字', required: true),
      ],
    ),
    (args) async {
      final ok = await NativeBridge.setClipboard(args['text'] as String? ?? '');
      return ok ? 'SUCCESS: 已写入剪贴板' : 'ERROR: 写入失败';
    },
  );

  // ==================== 记忆 ====================
  registry.register(
    const ToolDef(
      name: 'memory_add',
      description: '添加一条长期记忆（记录用户偏好、重要信息）',
      params: [
        ToolParam(name: 'text', type: 'string', description: '要记住的内容', required: true),
      ],
    ),
    (args) async {
      final text = (args['text'] as String? ?? '').trim();
      if (text.isEmpty) return 'ERROR: 内容为空';
      await MemoryStore.instance.addLongTerm(AppConfig.instance.memoryPersona, text);
      return 'SUCCESS: 已记住: $text';
    },
  );

  registry.register(
    const ToolDef(
      name: 'memory_list',
      description: '列出当前所有长期记忆',
    ),
    (args) async {
      final entries = await MemoryStore.instance.getLongTerm(AppConfig.instance.memoryPersona);
      if (entries.isEmpty) return '当前没有长期记忆';
      return '【长期记忆】\n${entries.map((e) => '- $e').join('\n')}';
    },
  );

  // ==================== 网络 ====================
  registry.register(
    const ToolDef(
      name: 'web_search',
      description: '联网搜索信息（返回搜索结果标题与链接）',
      params: [
        ToolParam(name: 'query', type: 'string', description: '搜索关键词', required: true),
      ],
    ),
    (args) => _webSearch(args['query'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'open_url',
      description: '用手机浏览器打开网址',
      params: [
        ToolParam(name: 'url', type: 'string', description: '完整网址', required: true),
      ],
    ),
    (args) => NativeBridge.openUrl(args['url'] as String? ?? ''),
  );

  // ==================== 文件（沙盒目录内） ====================
  registry.register(
    const ToolDef(
      name: 'file_list',
      description: '列出应用沙盒目录中的文件',
      params: [
        ToolParam(name: 'path', type: 'string', description: '相对目录，如 / 或 /downloads'),
      ],
    ),
    (args) async {
      final dir = await _sandboxDir(args['path'] as String? ?? '/');
      if (dir.startsWith('ERROR')) return dir;
      final files = Directory(dir).listSync();
      if (files.isEmpty) return '目录为空';
      return files.map((f) => f is File ? '[文件] ${p.basename(f.path)} (${f.lengthSync()}B)' : '[目录] ${p.basename(f.path)}/').join('\n');
    },
  );

  registry.register(
    const ToolDef(
      name: 'file_read',
      description: '读取沙盒目录中的文本文件',
      params: [
        ToolParam(name: 'path', type: 'string', description: '文件相对路径', required: true),
      ],
    ),
    (args) async {
      final path = await _sandboxFile(args['path'] as String? ?? '');
      if (path.startsWith('ERROR')) return path;
      if (!File(path).existsSync()) return 'ERROR: 文件不存在';
      try {
        final content = await File(path).readAsString();
        return content.length > 20000 ? '${content.substring(0, 20000)}\n...(过长已截断)' : content;
      } catch (e) {
        return 'ERROR: 读取失败: $e';
      }
    },
  );

  registry.register(
    const ToolDef(
      name: 'file_write',
      description: '写入文本文件到沙盒目录',
      params: [
        ToolParam(name: 'path', type: 'string', description: '文件相对路径（如 /note.txt）', required: true),
        ToolParam(name: 'content', type: 'string', description: '文件内容', required: true),
      ],
    ),
    (args) async {
      final path = await _sandboxFile(args['path'] as String? ?? '');
      if (path.startsWith('ERROR')) return path;
      try {
        await File(path).writeAsString(args['content'] as String? ?? '');
        return 'SUCCESS: 已写入 $path';
      } catch (e) {
        return 'ERROR: 写入失败: $e';
      }
    },
  );

  // ==================== 图片分析（多模态） ====================
  registry.register(
    const ToolDef(
      name: 'analyze_image',
      description: '分析图片（需要配置多模态模型）。用于分析截图或照片内容',
      params: [
        ToolParam(name: 'path', type: 'string', description: '图片路径（来自 ui_screenshot / camera_photo）', required: true),
        ToolParam(name: 'question', type: 'string', description: '要问图片的问题', required: true),
      ],
    ),
    (args) async {
      final path = args['path'] as String? ?? '';
      final question = args['question'] as String? ?? '请详细描述这张图片的内容';
      if (!AppConfig.instance.multimodalEnabled) {
        return 'ERROR: 未启用多模态图片分析，请先在设置中配置多模态模型';
      }
      return await LLMService.analyzeImage(question, path);
    },
  );

  // ==================== IoT 设备控制 ====================
  registry.register(
    const ToolDef(
      name: 'iot_list',
      description: '列出所有已配置的 IoT 设备',
    ),
    (args) async => IotService.instance.listDevices(),
  );

  registry.register(
    const ToolDef(
      name: 'iot_control',
      description: '向 IoT 设备发送控制指令（on/off 或预设指令）',
      params: [
        ToolParam(name: 'name', type: 'string', description: '设备名称', required: true),
        ToolParam(name: 'command', type: 'string', description: '指令：on / off 或设备预设指令', required: true),
      ],
    ),
    (args) => IotService.instance.sendCommand(
      args['name'] as String? ?? '',
      args['command'] as String? ?? '',
    ),
  );

  registry.register(
    const ToolDef(
      name: 'iot_add_device',
      description: '添加 IoT 设备（MQTT/TCP/UDP）',
      params: [
        ToolParam(name: 'name', type: 'string', description: '设备名称', required: true),
        ToolParam(name: 'protocol', type: 'string', description: '协议：mqtt/tcp/udp', required: true),
        ToolParam(name: 'host', type: 'string', description: '设备 IP 地址', required: true),
        ToolParam(name: 'port', type: 'int', description: '端口（MQTT默认1883）', required: true),
        ToolParam(name: 'topic', type: 'string', description: 'MQTT 主题（仅 MQTT 需要）'),
        ToolParam(name: 'device_type', type: 'string', description: 'bool(开关) 或 complex(复杂指令)'),
        ToolParam(name: 'on_msg', type: 'string', description: '开启指令内容（默认ON）'),
        ToolParam(name: 'off_msg', type: 'string', description: '关闭指令内容（默认OFF）'),
        ToolParam(name: 'presets', type: 'string', description: '预设指令，用逗号分隔'),
      ],
    ),
    (args) async {
      final name = args['name'] as String? ?? '';
      if (name.isEmpty) return 'ERROR: 设备名称不能为空';
      final protocol = args['protocol'] as String? ?? 'mqtt';
      final host = args['host'] as String? ?? '';
      if (host.isEmpty) return 'ERROR: 设备地址不能为空';
      final device = IotDevice(
        name: name,
        deviceType: args['device_type'] as String? ?? 'bool',
        protocol: protocol,
        host: host,
        port: (args['port'] as num?)?.toInt() ?? 1883,
        topic: args['topic'] as String?,
        username: args['username'] as String?,
        password: args['password'] as String?,
        onMsg: args['on_msg'] as String? ?? 'ON',
        offMsg: args['off_msg'] as String? ?? 'OFF',
        presets: (args['presets'] as String? ?? '')
            .split(',')
            .map((e) => e.trim())
            .where((e) => e.isNotEmpty)
            .toList(),
      );
      return await IotService.instance.addDevice(device);
    },
  );

  registry.register(
    const ToolDef(
      name: 'iot_remove_device',
      description: '删除 IoT 设备',
      params: [
        ToolParam(name: 'name', type: 'string', description: '设备名称', required: true),
      ],
    ),
    (args) => IotService.instance.removeDevice(args['name'] as String? ?? ''),
  );

  // ==================== 电脑协作 ====================
  registry.register(
    const ToolDef(
      name: 'pc_connect',
      description: '测试与电脑 TG HELPER 的连接',
    ),
    (args) => PcBridge.instance.testConnection(),
  );

  registry.register(
    const ToolDef(
      name: 'pc_status',
      description: '查询电脑 TG AI 的状态（人格、模型、记忆数量）',
    ),
    (args) => PcBridge.instance.getStatus(),
  );

  registry.register(
    const ToolDef(
      name: 'pc_task',
      description: '委派一个任务让电脑上的 TG AI 执行（电脑拥有手机没有的能力：文件处理、浏览器、办公文档、开发等）',
      params: [
        ToolParam(name: 'task', type: 'string', description: '要电脑完成的任务描述', required: true),
        ToolParam(name: 'persona', type: 'string', description: '使用的电脑人格（默认 TGAI）'),
      ],
    ),
    (args) => PcBridge.instance.delegateTaskAsync(
      args['task'] as String? ?? '',
      persona: args['persona'] as String?,
    ),
  );

  registry.register(
    const ToolDef(
      name: 'pc_tool_list',
      description: '获取电脑工具的分类抽屉（极简分类名列表），概览电脑有哪些能力；需要某分类详细工具介绍时再用 pc_tool_getlist',
    ),
    (args) => PcBridge.instance.listPcTools(),
  );

  registry.register(
    const ToolDef(
      name: 'pc_tool_getlist',
      description: '获取电脑某分类下全部工具的详细介绍和注意事项（调用提示词），拿到后再用 pc_tool_execute 直接执行电脑工具',
      params: [
        ToolParam(name: 'category', type: 'string', description: '分类名或关键词（先 pc_tool_list 查看全部分类），如"办公文档""文件读写""浏览器"', required: true),
      ],
    ),
    (args) => PcBridge.instance.getPcToolPrompt(args['category'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'pc_tool_execute',
      description: '直接调用电脑上的工具执行（绕过电脑 AI，由手机 AI 直接驱动电脑能力：文件/浏览器/办公文档/代码/Git/图片视频等），参数按 pc_tool_list 查到的参数名传入',
      params: [
        ToolParam(name: 'tool', type: 'string', description: '电脑工具名称（先用 pc_tool_list 查询）', required: true),
        ToolParam(name: 'tool_input', type: 'object', description: '工具参数 JSON 对象，如 {"filepath": "C:/xxx"}', required: true),
      ],
    ),
    (args) => PcBridge.instance.executePcTool(
      args['tool'] as String? ?? '',
      (args['tool_input'] as Map?)?.cast<String, dynamic>() ?? {},
    ),
  );

  // ====== 购物助手（电商比价 + 自动加购物车，驱动电脑浏览器执行） ======
  // 首次使用需在电脑完成一次登录（pc_shop_open_login 打开登录页），之后全自动
  registry.register(
    const ToolDef(
      name: 'pc_shop_status',
      description: '查看京东/淘宝/拼多多登录状态（购物前先查这个，确认哪些平台可用）',
    ),
    (args) => PcBridge.instance.executePcTool('shop_status', const {}),
  );

  registry.register(
    const ToolDef(
      name: 'pc_shop_open_login',
      description: '在电脑上打开某电商平台的登录页（仅首次需要：用户用 App 扫码或手机验证码登录一次，之后登录态自动保存）。platform: jd/taobao/pdd',
      params: [
        ToolParam(name: 'platform', type: 'string', description: '平台: jd 京东 / taobao 淘宝 / pdd 拼多多', required: true),
      ],
    ),
    (args) => PcBridge.instance.executePcTool(
        'shop_open_login', {'platform': args['platform'] as String? ?? ''}),
  );

  registry.register(
    const ToolDef(
      name: 'pc_shop_search',
      description: '在电商平台搜索商品（价格/店铺/链接）。platform: jd/taobao/pdd/auto（auto=三平台全搜）',
      params: [
        ToolParam(name: 'keyword', type: 'string', description: '商品关键词，如"FR4 PCB板"', required: true),
        ToolParam(name: 'platform', type: 'string', description: 'jd/taobao/pdd/auto（默认 auto）'),
        ToolParam(name: 'max_items', type: 'int', description: '每平台最多返回条数（默认 8）'),
      ],
    ),
    (args) => PcBridge.instance.executePcTool('shop_search', {
      'keyword': args['keyword'] as String? ?? '',
      'platform': args['platform'] as String? ?? 'auto',
      'max_items': (args['max_items'] as num?)?.toInt() ?? 8,
    }),
  );

  registry.register(
    const ToolDef(
      name: 'pc_shop_compare',
      description: '全网比价：在京东/淘宝/拼多多搜索同一商品，自动汇总并按价格从低到高排序，找出全网最便宜的平台',
      params: [
        ToolParam(name: 'keyword', type: 'string', description: '商品关键词，如"ESP32开发板"', required: true),
        ToolParam(name: 'max_items', type: 'int', description: '每平台最多返回条数（默认 5）'),
      ],
    ),
    (args) => PcBridge.instance.executePcTool('shop_compare', {
      'keyword': args['keyword'] as String? ?? '',
      'max_items': (args['max_items'] as num?)?.toInt() ?? 5,
    }),
  );

  registry.register(
    const ToolDef(
      name: 'pc_shop_add_cart',
      description: '把商品加入电商平台购物车（url 传商品链接，自动识别平台）。加入后用 pc_shop_cart 复核',
      params: [
        ToolParam(name: 'url', type: 'string', description: '商品链接（来自 pc_shop_search 结果）', required: true),
        ToolParam(name: 'count', type: 'int', description: '购买数量（默认 1）'),
      ],
    ),
    (args) => PcBridge.instance.executePcTool('shop_add_cart', {
      'url': args['url'] as String? ?? '',
      'count': (args['count'] as num?)?.toInt() ?? 1,
    }),
  );

  registry.register(
    const ToolDef(
      name: 'pc_shop_cart',
      description: '查看某平台购物车当前内容（复核加购结果）。platform: jd/taobao/pdd',
      params: [
        ToolParam(name: 'platform', type: 'string', description: '平台: jd/taobao/pdd', required: true),
      ],
    ),
    (args) => PcBridge.instance.executePcTool(
        'shop_cart', {'platform': args['platform'] as String? ?? ''}),
  );

  registry.register(
    const ToolDef(
      name: 'pc_memory_pull',
      description: '从电脑拉取长期记忆（实现记忆互通）',
    ),
    (args) => PcBridge.instance.pullMemory(),
  );

  registry.register(
    const ToolDef(
      name: 'pc_memory_push',
      description: '将手机上的长期记忆推送到电脑（实现记忆互通）',
    ),
    (args) async {
      final entries = await MemoryStore.instance.exportLongTerm(AppConfig.instance.memoryPersona);
      return await PcBridge.instance.pushMemory(entries);
    },
  );

  registry.register(
    const ToolDef(
      name: 'pc_memory_status',
      description: '查询电脑上的记忆概况',
    ),
    (args) => PcBridge.instance.memoryStatus(),
  );

  // ==================== 工具管理（抽屉式检索） ====================
  registry.register(
    const ToolDef(
      name: 'tool_help',
      description: '查询某个工具的完整参数说明。当你不确定工具参数/用法时先调用此工具',
      params: [
        ToolParam(name: 'name', type: 'string', description: '工具名称（可用 tool_list 查看全部工具）', required: true),
      ],
    ),
    (args) async => registry.getToolHelp(args['name'] as String? ?? ''),
  );

  registry.register(
    const ToolDef(
      name: 'tool_list',
      description: '列出全部工具的分类目录（工具名 + 一句话用途），了解有哪些可用工具',
    ),
    (args) async => registry.buildToolCatalog(),
  );

  return registry;
}

// ==================== 辅助函数 ====================

Future<String> _sandboxRoot() async {
  final dir = await getApplicationDocumentsDirectory();
  final root = Directory(p.join(dir.path, 'tg_files'));
  if (!root.existsSync()) root.createSync(recursive: true);
  return root.path;
}

/// 解析沙盒目录路径，防止越权访问
Future<String> _sandboxDir(String rel) async {
  final root = await _sandboxRoot();
  final clean = rel.replaceAll('\\', '/');
  final normalized = clean.startsWith('/') ? clean.substring(1) : clean;
  final target = p.normalize(p.join(root, normalized));
  if (!target.startsWith(root)) return 'ERROR: 路径越权';
  return target;
}

Future<String> _sandboxFile(String rel) async {
  final root = await _sandboxRoot();
  final clean = rel.replaceAll('\\', '/');
  final normalized = clean.startsWith('/') ? clean.substring(1) : clean;
  final target = p.normalize(p.join(root, normalized));
  if (!target.startsWith(root)) return 'ERROR: 路径越权';
  final dir = p.dirname(target);
  Directory(dir).createSync(recursive: true);
  return target;
}

/// Bing 网页搜索（无需 API Key）
Future<String> _webSearch(String query) async {
  if (query.trim().isEmpty) return 'ERROR: 搜索关键词为空';
  try {
    final uri = Uri.parse('https://www.bing.com/search?q=${Uri.encodeQueryComponent(query)}');
    final client = HttpClient()
      ..connectionTimeout = const Duration(seconds: 15);
    final request = await client.getUrl(uri);
    request.headers.set(HttpHeaders.userAgentHeader,
        'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0 Safari/537.36');
    request.headers.set(HttpHeaders.acceptHeader, 'text/html');
    final response = await request.close().timeout(const Duration(seconds: 20));
    final body = await response.transform(utf8.decoder).join();
    client.close();

    // 提取搜索结果标题和链接
    final results = <String>[];
    final liPattern = RegExp(r'<li class="b_algo".*?</li>', dotAll: true);
    for (final m in liPattern.allMatches(body)) {
      if (results.length >= 8) break;
      final block = m.group(0)!;
      final titleMatch = RegExp(r'<h2><a[^>]*>(.*?)</a></h2>', dotAll: true).firstMatch(block);
      final linkMatch = RegExp(r'<h2><a[^>]*href="([^"]+)"').firstMatch(block);
      if (titleMatch != null) {
        final title = titleMatch.group(1)!
            .replaceAll(RegExp(r'<[^>]+>'), '')
            .replaceAll('&amp;', '&')
            .trim();
        final link = linkMatch?.group(1) ?? '';
        results.add('$title\n  $link');
      }
    }
    if (results.isEmpty) {
      // 降级：提取所有标题
      final titlePattern = RegExp(r'<h2[^>]*><a[^>]*>(.*?)</a></h2>', dotAll: true);
      var i = 0;
      for (final m in titlePattern.allMatches(body)) {
        if (i >= 8) break;
        final title = m.group(1)!.replaceAll(RegExp(r'<[^>]+>'), '').trim();
        if (title.isNotEmpty) results.add(title);
        i++;
      }
    }
    if (results.isEmpty) return '搜索未返回结果，请尝试更换关键词';
    return '【搜索结果】\n${results.map((e) => '• $e').join('\n')}';
  } catch (e) {
    return 'ERROR: 搜索失败: $e';
  }
}