import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:http/http.dart' as http;

import '../app_config.dart';
import 'native_bridge.dart';

/// App 前后台状态（main.dart 通过 WidgetsBindingObserver 维护更新）
class AppForeground {
  static bool isForeground = true;
}

/// 电脑协作桥接：手机 ↔ 电脑 TG HELPER
/// - 委派任务给电脑 Agent 执行（异步提交 + 轮询，完成后通知）
/// - 记忆双向同步
/// - 连接测试 / 状态查询
class PcBridge {
  static final PcBridge instance = PcBridge._();

  PcBridge._();

  Uri? get _base => _buildUri(AppConfig.instance.pcBridgeUrl);

  Uri? _buildUri(String baseUrl) {
    final url = baseUrl.trim();
    if (url.isEmpty) return null;
    final normalized = url.endsWith('/')
        ? url.substring(0, url.length - 1)
        : url;
    return Uri.parse(normalized);
  }

  Map<String, String> get _headers {
    final cfg = AppConfig.instance;
    return {
      'Content-Type': 'application/json',
      if (cfg.pcBridgeToken.isNotEmpty) 'X-API-Key': cfg.pcBridgeToken,
    };
  }

  /// 请求头 + 设备标识（供电脑 GUI 显示已连接设备）
  Future<Map<String, String>> _headersWithDevice() async {
    final h = _headers;
    try {
      final name = await NativeBridge.getDeviceName();
      if (name.isNotEmpty && !name.startsWith('ERROR')) {
        h['X-Device-Name'] = name;
      }
    } catch (_) {}
    return h;
  }
  bool get isConfigured => AppConfig.instance.pcBridgeUrl.isNotEmpty;

  Future<Map<String, dynamic>> _get(String path,
      {Map<String, String>? query}) async {
    final base = _base;
    if (base == null) return {'success': false, 'error': '未配置电脑地址'};
    var uri = base.replace(path: '${base.path}$path');
    if (query != null) {
      uri = uri.replace(queryParameters: query);
    }
    try {
      final resp = await http
          .get(uri, headers: await _headersWithDevice())
          .timeout(const Duration(seconds: 10));
      if (resp.statusCode == 200) {
        return jsonDecode(utf8.decode(resp.bodyBytes)) as Map<String, dynamic>;
      }
      return {'success': false, 'error': 'HTTP $resp.statusCode: ${resp.body}'};
    } catch (e) {
      return {'success': false, 'error': '网络异常: $e'};
    }
  }

  Future<Map<String, dynamic>> _post(String path,
      [Map<String, dynamic>? body]) async {
    final base = _base;
    if (base == null) return {'success': false, 'error': '未配置电脑地址'};
    final uri = base.replace(path: '${base.path}$path');
    try {
      final resp = await http
          .post(uri, headers: await _headersWithDevice(), body: jsonEncode(body ?? {}))
          .timeout(const Duration(minutes: 10));
      if (resp.statusCode == 200) {
        return jsonDecode(utf8.decode(resp.bodyBytes)) as Map<String, dynamic>;
      }
      return {'success': false, 'error': 'HTTP $resp.statusCode: ${resp.body}'};
    } catch (e) {
      return {'success': false, 'error': '网络异常: $e'};
    }
  }

  /// 测试连接（GET /api/bridge/info）
  /// 把手机当前管理的眼镜状态报给电脑。
  ///
  /// 眼镜上输验证码不方便，所以由手机完成"注册到电脑"：手机连眼镜走 BLE，手机连电脑走本接口。
  /// 电脑侧 25 秒没收到刷新就视为离线，因此调用方应保持周期性上报。
  Future<String> registerGlasses(Map<String, dynamic> glasses) async {
    final r = await _post('/api/clients/relay', {'glasses': glasses});
    if (r['success'] == true) return 'OK';
    return 'ERROR: ${r['error']}';
  }

  Future<String> testConnection() async {
    final result = await _get('/api/bridge/info');
    if (result['success'] == true) {
      final data = result['data'] as Map<String, dynamic>? ?? {};
      return 'SUCCESS: 已连接电脑「${data['hostname'] ?? 'unknown'}」，版本 ${data['version'] ?? '未知'}\n'
          '功能: ${(data['features'] as List?)?.join(", ") ?? '未知'}';
    }
    return 'ERROR: 连接失败 - ${result['error']}';
  }

  /// 查询电脑 Agent 状态
  Future<String> getStatus() async {
    final result = await _get('/api/agent/status');
    if (result['success'] == true) {
      final d = result['data'] as Map<String, dynamic>? ?? {};
      return '电脑 Agent 状态:\n'
          '  人格: ${d['persona']}\n'
          '  模型: ${d['model']} (${d['base_url']})\n'
          '  长期记忆: ${d['long_term_count'] ?? 0} 条\n'
          '  桥接版本: ${d['bridge_version']}';
    }
    return 'ERROR: ${result['error']}';
  }

  /// 电脑任务完成事件流（status: done/error + final/error 内容）
  final _taskEvents = StreamController<Map<String, dynamic>>.broadcast();
  Stream<Map<String, dynamic>> get taskEvents => _taskEvents.stream;

  /// 委派任务给电脑 Agent 执行（异步）
  /// 立即返回「已提交」，后台每 3 秒轮询状态：
  /// - App 后台 → 系统通知 + 悬浮面板消息
  /// - App 前台 → 通过 [taskEvents] 推送给界面/AI 展示
  Future<String> delegateTaskAsync(String task,
      {String? persona, bool? autoConfirm, int maxIterations = 30}) async {
    final result = await _post('/api/agent/task', {
      'task': task,
      'persona': persona ?? AppConfig.instance.pcPersona,
      'auto_confirm': autoConfirm ?? AppConfig.instance.pcAutoConfirm,
      'max_iterations': maxIterations,
    });
    if (result['success'] != true) {
      return 'ERROR: 电脑任务提交失败 - ${result['error']}';
    }
    final data = result['data'] as Map<String, dynamic>? ?? {};
    final taskId = data['task_id']?.toString() ?? '';
    if (taskId.isEmpty) return 'ERROR: 电脑未返回任务编号';
    _watchTask(taskId);
    return '已提交电脑执行（任务号 $taskId）。电脑完成后会通知你。';
  }

  /// 查询电脑任务状态（轮询用）
  Future<Map<String, dynamic>> getTaskStatus(String taskId) async {
    return await _get('/api/agent/task/status/$taskId');
  }

  /// 后台轮询任务状态，完成后发出事件 + 视前后台决定通知方式
  void _watchTask(String taskId) {
    var polls = 0;
    Timer.periodic(const Duration(seconds: 3), (timer) async {
      polls++;
      final st = await getTaskStatus(taskId);
      final data = st['data'] as Map<String, dynamic>?;
      final status = data?['status']?.toString() ?? 'unknown';
      if (status == 'done' || status == 'error' || polls >= 600) {
        timer.cancel();
        final ev = {
          'task_id': taskId,
          'status': status == 'done' ? 'done' : 'error',
          'final': data?['final']?.toString() ?? '',
          'error': data?['error']?.toString() ?? '任务超时未完成',
        };
        _taskEvents.add(ev);
        _notifyCompletion(ev);
      }
    });
  }

  /// 后台时发系统通知 + 悬浮面板消息；前台由界面/AI 直接展示
  void _notifyCompletion(Map<String, dynamic> ev) {
    if (AppForeground.isForeground) return;
    final done = ev['status'] == 'done';
    final title = done ? '电脑任务完成' : '电脑任务失败';
    final body = done
        ? ((ev['final']?.toString().isNotEmpty ?? false)
            ? ev['final'].toString()
            : '电脑已完成任务')
        : (ev['error']?.toString() ?? '未知错误');
    NativeBridge.postNotification(title, body);
    NativeBridge.addTaskPanelMessage('$title：$body');
  }

  /// 获取电脑工具分类抽屉（极简分类名，不占上下文；详细用 getPcToolPrompt）
  Future<String> listPcTools() async {
    final result = await _get('/api/tools/list');
    if (result['success'] != true) {
      return 'ERROR: 获取电脑工具分类失败 - ${result['error']}';
    }
    final data = result['data'] as Map<String, dynamic>? ?? {};
    final categories = (data['categories'] as List?) ?? [];
    if (categories.isEmpty) return '电脑当前没有可用工具分类';
    final sb = StringBuffer(
        '电脑工具分类（共 ${categories.length} 个，用 pc_tool_getlist 取某分类全部工具的详细介绍）：\n');
    for (final c in categories) {
      sb.writeln('· $c');
    }
    return sb.toString();
  }

  /// 按分类获取电脑工具详细介绍 + 注意事项（tool_prompts 抽屉全文）
  Future<String> getPcToolPrompt(String keyword) async {
    final result = await _get('/api/tools/prompt', query: {'keyword': keyword});
    if (result['success'] != true) {
      return 'ERROR: ${result['error']}';
    }
    final data = result['data'] as Map<String, dynamic>? ?? {};
    final content = data['content']?.toString() ?? '';
    return content.length > 8000
        ? '${content.substring(0, 8000)}\n...(内容过长已截断，可按需继续查询)'
        : content;
  }

  /// 直接调用电脑工具（绕过电脑 AI），返回工具执行结果
  Future<String> executePcTool(String name, Map<String, dynamic> args) async {
    final result = await _post('/api/tools/execute', {
      'tool': name,
      'tool_input': args,
    });
    if (result['success'] != true) {
      return 'ERROR: 电脑工具 $name 执行失败 - ${result['error']}';
    }
    final data = result['data'] as Map<String, dynamic>? ?? {};
    final r = data['result'];
    if (r == null) return '电脑工具 $name 已执行（无返回）';
    final s = '$r';
    return s.length > 6000 ? '${s.substring(0, 6000)}\n...(已截断)' : s;
  }

  /// 从电脑拉取记忆
  Future<String> pullMemory() async {
    final cfg = AppConfig.instance;
    final result = await _get('/api/memory/export',
        query: {'persona': cfg.pcPersona});
    if (result['success'] == true) {
      final data = result['data'] as Map<String, dynamic>? ?? {};
      final longTerm = (data['long_term'] as List?)?.cast<String>() ?? [];
      final summaries = (data['summaries'] as List?)?.cast<String>() ?? [];
      final sb = StringBuffer();
      sb.writeln('SUCCESS: 已从电脑拉取 ${longTerm.length} 条长期记忆');
      if (summaries.isNotEmpty) {
        sb.writeln('历史摘要:');
        for (final s in summaries.take(5)) {
          sb.writeln('  $s');
        }
      }
      return sb.toString();
    }
    return 'ERROR: 拉取失败 - ${result['error']}';
  }

  /// 将本地长期记忆推送到电脑
  Future<String> pushMemory(List<String> entries) async {
    final cfg = AppConfig.instance;
    if (entries.isEmpty) return 'SUCCESS: 本地没有长期记忆需要同步';
    final result = await _post('/api/memory/import', {
      'persona': cfg.pcPersona,
      'memory': {'long_term': entries},
    });
    if (result['success'] == true) {
      final data = result['data'] as Map<String, dynamic>? ?? {};
      return 'SUCCESS: 已推送 ${data['long_term'] ?? 0} 条记忆到电脑（跳过重复 ${data['skipped'] ?? 0} 条）';
    }
    return 'ERROR: 推送失败 - ${result['error']}';
  }

  /// 查询电脑记忆概况
  Future<String> memoryStatus() async {
    final cfg = AppConfig.instance;
    final result =
        await _get('/api/memory/status', query: {'persona': cfg.pcPersona});
    if (result['success'] == true) {
      final d = result['data'] as Map<String, dynamic>? ?? {};
      return '电脑记忆概况:\n'
          '  长期记忆: ${d['long_term_count'] ?? 0} 条\n'
          '  短期记忆: ${d['short_term_lines'] ?? 0} 行\n'
          '  对话摘要: ${d['summaries'] ?? 0} 条';
    }
    return 'ERROR: ${result['error']}';
  }

  /// 局域网发现 TG HELPER 电脑（UDP 广播，无需摄像头扫码）
  /// 返回 [{name, ip}]，电脑端桥接服务需已开启
  static Future<List<Map<String, String>>> discoverPcs() async {
    final entries = <String>[];
    RawDatagramSocket? socket;
    try {
      final bound = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      socket = bound;
      bound.broadcastEnabled = true;
      bound.listen((event) {
        if (event == RawSocketEvent.read) {
          final dg = bound.receive();
          if (dg != null) {
            final msg = String.fromCharCodes(dg.data);
            if (msg.startsWith('TG_HELPER_RESP:')) {
              final parts = msg.split(':');
              if (parts.length >= 3 && dg.address.address.isNotEmpty) {
                final entry = '${parts[1]}|${dg.address.address}';
                if (!entries.contains(entry)) entries.add(entry);
              }
            }
          }
        }
      });
      final payload = utf8.encode('TG_HELPER_DISCOVER');
      // 全局广播 + 各网卡所在子网广播，提高小米/路由器环境下的发现率
      try {
        bound.send(payload, InternetAddress('255.255.255.255'), 5002);
      } catch (_) {}
      try {
        final interfaces = await NetworkInterface.list(
            type: InternetAddressType.IPv4, includeLinkLocal: false);
        for (final ni in interfaces) {
          for (final addr in ni.addresses) {
            final parts = addr.address.split('.');
            if (parts.length == 4) {
              try {
                bound.send(
                    payload,
                    InternetAddress(
                        '${parts[0]}.${parts[1]}.${parts[2]}.255'),
                    5002);
              } catch (_) {}
            }
          }
        }
      } catch (_) {}
      await Future.delayed(const Duration(milliseconds: 2500));
    } catch (_) {
      return [];
    } finally {
      socket?.close();
    }
    return entries
        .map((e) {
          final p = e.split('|');
          return {'name': p[0], 'ip': p[1]};
        })
        .toList();
  }

  /// 用电脑 GUI 上显示的配对验证码换取连接信息（无需摄像头扫码）
  /// [host] 为电脑局域网 IP
  Future<Map<String, dynamic>> pairWithCode(String host, String code) async {
    try {
      final resp = await http
          .post(
            Uri.parse('http://$host:5001/api/bridge/code'),
            headers: {'Content-Type': 'application/json'},
            body: jsonEncode({'code': code}),
          )
          .timeout(const Duration(seconds: 8));
      if (resp.statusCode == 200) {
        return jsonDecode(utf8.decode(resp.bodyBytes))
            as Map<String, dynamic>;
      }
      return {'success': false, 'error': 'HTTP ${resp.statusCode}: ${resp.body}'};
    } catch (e) {
      return {'success': false, 'error': '网络异常: $e'};
    }
  }
}