/// 工具定义与注册表
class ToolDef {
  final String name;
  final String description;
  final List<ToolParam> params;

  const ToolDef({required this.name, required this.description, this.params = const []});
}

class ToolParam {
  final String name;
  final String type; // string / int / bool
  final String description;
  final bool required;

  const ToolParam({
    required this.name,
    required this.type,
    required this.description,
    this.required = false,
  });
}

typedef ToolHandler = Future<String> Function(Map<String, dynamic> args);

/// 工具注册表：维护工具清单并执行工具调用
class ToolRegistry {
  final Map<String, ToolDef> _defs = {};
  final Map<String, ToolHandler> _handlers = {};

  void register(ToolDef def, ToolHandler handler) {
    _defs[def.name] = def;
    _handlers[def.name] = handler;
  }

  bool has(String name) => _handlers.containsKey(name);

  Future<String> execute(String name, Map<String, dynamic> args) async {
    final handler = _handlers[name];
    if (handler == null) return '错误：未知工具 $name';
    try {
      return await handler(args);
    } catch (e) {
      return '工具 $name 执行异常：$e';
    }
  }

  /// 生成系统提示词中的工具说明
  String buildToolGuide() {
    final sb = StringBuffer();
    sb.writeln('【可用工具清单】');
    for (final def in _defs.values) {
      sb.writeln('- ${def.name}: ${def.description}');
      if (def.params.isNotEmpty) {
        final params = def.params
            .map((p) => '${p.name}(${p.type}${p.required ? "必填" : "可选"}, ${p.description})')
            .join(', ');
        sb.writeln('  参数: $params');
      }
    }
    return sb.toString();
  }

  /// 常驻核心工具（每次调用都给完整说明）
  static const coreTools = <String>{
    'ui_dump', 'ui_click', 'ui_long_press', 'ui_swipe', 'ui_scroll', 'ui_input',
    'ui_global_action', 'ui_foreground_app', 'ui_open_app', 'ui_app_list',
    'ui_system_setting', 'sys_action', 'ui_screenshot', 'ui_ocr', 'ui_ocr_click',
    'memory_add', 'memory_list',
  };

  /// 核心工具完整说明（常驻提示词）
  String buildCoreToolGuide() {
    final sb = StringBuffer();
    sb.writeln('【核心工具（可直接使用）】');
    for (final def in _defs.values) {
      if (!coreTools.contains(def.name)) continue;
      _writeToolDetail(sb, def);
    }
    return sb.toString();
  }

  /// 抽屉工具的极简介绍（降低 AI 选择工具的理解成本）
  static const _toolShortDescs = <String, String>{
    'sensor_all': '全部传感器数据',
    'sensor_get': '单个传感器数据',
    'battery_info': '电池电量/充电状态',
    'device_info': '设备信息',
    'camera_photo': '拍照',
    'tts_speak': '语音朗读文字',
    'tts_stop': '停止朗读',
    'voice_listen': '语音识别（听用户说话）',
    'clipboard_get': '读取剪贴板',
    'clipboard_set': '写入剪贴板',
    'web_search': '联网搜索信息',
    'open_url': '用浏览器打开网址',
    'file_list': '列出沙盒文件',
    'file_read': '读取文件内容',
    'file_write': '写入文件',
    'analyze_image': '多模态分析图片/截图',
    'iot_list': '列出IoT设备',
    'iot_control': '控制IoT设备（开/关）',
    'iot_add_device': '添加IoT设备',
    'iot_remove_device': '删除IoT设备',
    'pc_connect': '测试电脑连接',
    'pc_status': '查看电脑AI状态',
    'pc_task': '委派任务给电脑执行',
    'pc_tool_list': '电脑工具分类抽屉',
    'pc_tool_getlist': '某分类工具详细介绍',
    'pc_tool_execute': '直接调用电脑工具',
    'pc_shop_status': '电商登录状态（京东/淘宝/拼多多）',
    'pc_shop_open_login': '电脑打开电商登录页（首次登录一次）',
    'pc_shop_search': '电商搜索商品',
    'pc_shop_compare': '全网比价（自动找最便宜）',
    'pc_shop_add_cart': '加入电商购物车',
    'pc_shop_cart': '查看电商购物车',
    'pc_memory_pull': '从电脑拉取记忆',
    'pc_memory_push': '推送记忆到电脑',
    'pc_memory_status': '电脑记忆概况',
    'tool_help': '查某个工具的完整参数',
    'tool_list': '查看完整工具目录',
  };

  /// 全部工具的分类目录（极简介绍，按需用 tool_help 查完整说明）
  String buildToolCatalog() {
    final groups = <String, List<ToolDef>>{};
    for (final def in _defs.values) {
      if (coreTools.contains(def.name)) continue; // 核心工具已常驻，目录只列抽屉工具
      groups.putIfAbsent(_categoryOf(def.name), () => []).add(def);
    }
    final sb = StringBuffer();
    sb.writeln('【工具目录（按分类极简介绍，需要用时 tool_help(name=工具名) 查完整参数）】');
    groups.forEach((cat, defs) {
      final items = defs.map((d) => '${d.name}(${_toolShortDescs[d.name] ?? d.description})').join('，');
      sb.writeln('● $cat: $items');
    });
    return sb.toString();
  }

  /// 查询单个工具的完整说明（含参数）
  String getToolHelp(String name) {
    final def = _defs[name.trim()];
    if (def == null) {
      final names = _defs.keys.where((n) => n.contains(name.trim())).toList();
      if (names.isNotEmpty) {
        final sb = StringBuffer();
        for (final n in names.take(10)) {
          _writeToolDetail(sb, _defs[n]!);
        }
        return sb.toString();
      }
      return '未找到工具「$name」。可用 tool_list 查看全部工具目录';
    }
    final sb = StringBuffer();
    _writeToolDetail(sb, def);
    return sb.toString();
  }

  void _writeToolDetail(StringBuffer sb, ToolDef def) {
    sb.writeln('- ${def.name}: ${def.description}');
    if (def.params.isNotEmpty) {
      final params = def.params
          .map((p) => '${p.name}(${p.type}${p.required ? "必填" : "可选"}: ${p.description})')
          .join(', ');
      sb.writeln('  参数: $params');
    }
  }

  /// 按工具名推断分类
  String _categoryOf(String name) {
    if (name.startsWith('sensor_') || name == 'battery_info' || name == 'device_info') {
      return '传感器/设备';
    }
    if (name == 'camera_photo') return '摄像头';
    if (name.startsWith('tts_') || name == 'voice_listen') return '语音';
    if (name.startsWith('clipboard_')) return '剪贴板';
    if (name == 'web_search' || name == 'open_url') return '网络';
    if (name.startsWith('file_')) return '文件';
    if (name == 'analyze_image') return '图片分析';
    if (name.startsWith('iot_')) return 'IoT 设备';
    if (name.startsWith('pc_')) {
      if (name.startsWith('pc_shop_')) return '购物助手';
      return '电脑协作';
    }
    if (name == 'tool_help' || name == 'tool_list') return '工具管理';
    return '其他';
  }
}