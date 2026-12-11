import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:http/http.dart' as http;

import '../app_config.dart';

/// LLM 调用服务（OpenAI 兼容协议）
/// - 支持普通文本 / 深度思考（reasoning_content 包装为 <think>）
/// - 支持多模态（本地图片 base64 上传）
class LLMService {
  static const _timeout = Duration(minutes: 5);

  /// 通用聊天调用，返回模型原始文本
  static Future<String> chat(
    List<Map<String, dynamic>> messages, {
    String? apiKey,
    String? baseUrl,
    String? model,
    double? temperature,
    int? maxTokens,
    bool thinking = false,
    String reasoningEffort = 'high',
  }) async {
    final cfg = AppConfig.instance;
    final key = apiKey ?? cfg.apiKey;
    final url = baseUrl ?? cfg.baseUrl;
    final mdl = model ?? cfg.model;
    if (key.isEmpty) {
      return jsonEncode({'finish': true, 'message': 'ERROR: 尚未配置 API Key，请先在设置中配置'});
    }

    final payload = <String, dynamic>{
      'model': mdl,
      'messages': messages,
      'temperature': temperature ?? cfg.temperature,
      'max_tokens': maxTokens ?? cfg.maxTokens,
    };
    if (thinking) {
      final isDeepseek = mdl.toLowerCase().contains('deepseek');
      if (isDeepseek) {
        payload['thinking'] = {'type': 'enabled'};
        payload['reasoning_effort'] = reasoningEffort;
      } else {
        payload['reasoning_effort'] = reasoningEffort;
      }
    }

    final uri = _buildUri(url, '/chat/completions');
    try {
      final resp = await http
          .post(
            uri,
            headers: {
              'Authorization': 'Bearer $key',
              'Content-Type': 'application/json',
            },
            body: jsonEncode(payload),
          )
          .timeout(_timeout);
      if (resp.statusCode != 200) {
        return jsonEncode({
          'finish': true,
          'message': 'ERROR: LLM 调用失败 HTTP ${resp.statusCode}: ${resp.body.length > 200 ? resp.body.substring(0, 200) : resp.body}'
        });
      }
      final data = jsonDecode(utf8.decode(resp.bodyBytes));
      final choice = (data['choices'] as List?)?[0];
      if (choice == null) {
        return jsonEncode({'finish': true, 'message': 'ERROR: LLM 返回格式异常'});
      }
      final message = choice['message'] ?? {};
      var content = message['content']?.toString() ?? '';
      final reasoning = message['reasoning_content']?.toString() ??
          message['reasoning']?.toString() ??
          message['thinking']?.toString();
      if (reasoning != null && reasoning.isNotEmpty) {
        content = '<think>$reasoning</think>\n<final>$content</final>';
      }
      return content;
    } catch (e) {
      return jsonEncode({'finish': true, 'message': 'ERROR: 网络异常: $e'});
    }
  }

  /// 流式聊天调用（SSE），onDelta 逐段回调增量内容，返回完整文本
  /// 深度思考模式：reasoning_content 与 content 分开流式
  static Future<String> chatStream(
    List<Map<String, dynamic>> messages, {
    String? apiKey,
    String? baseUrl,
    String? model,
    double? temperature,
    int? maxTokens,
    bool thinking = false,
    String reasoningEffort = 'high',
    required void Function(String delta) onDelta,
  }) async {
    final cfg = AppConfig.instance;
    final key = apiKey ?? cfg.apiKey;
    final url = baseUrl ?? cfg.baseUrl;
    final mdl = model ?? cfg.model;
    if (key.isEmpty) {
      return jsonEncode({'finish': true, 'message': 'ERROR: 尚未配置 API Key，请先在设置中配置'});
    }

    final payload = <String, dynamic>{
      'model': mdl,
      'messages': messages,
      'temperature': temperature ?? cfg.temperature,
      'max_tokens': maxTokens ?? cfg.maxTokens,
      'stream': true,
    };
    if (thinking) {
      final isDeepseek = mdl.toLowerCase().contains('deepseek');
      if (isDeepseek) {
        payload['thinking'] = {'type': 'enabled'};
        payload['reasoning_effort'] = reasoningEffort;
      } else {
        payload['reasoning_effort'] = reasoningEffort;
      }
    }

    final uri = _buildUri(url, '/chat/completions');
    final client = http.Client();
    try {
      final request = http.Request('POST', uri)
        ..headers.addAll({
          'Authorization': 'Bearer $key',
          'Content-Type': 'application/json',
        })
        ..body = jsonEncode(payload);
      final resp = await client.send(request).timeout(_timeout);
      if (resp.statusCode != 200) {
        final body = await resp.stream.bytesToString();
        return jsonEncode({
          'finish': true,
          'message': 'ERROR: LLM 调用失败 HTTP ${resp.statusCode}: ${body.length > 200 ? body.substring(0, 200) : body}'
        });
      }
      final full = StringBuffer();
      await for (final line
          in resp.stream.transform(utf8.decoder).transform(const LineSplitter())) {
        final trimmed = line.trim();
        if (trimmed.isEmpty || !trimmed.startsWith('data:')) continue;
        final data = trimmed.substring(5).trim();
        if (data == '[DONE]') break;
        try {
          final obj = jsonDecode(data);
          final choice = (obj['choices'] as List?)?[0];
          if (choice == null) continue;
          final delta = choice['delta'] ?? {};
          final reasoning = (delta['reasoning_content']?.toString() ??
                  delta['reasoning']?.toString() ??
                  delta['thinking']?.toString()) ??
              '';
          final content = delta['content']?.toString() ?? '';
          if (reasoning.isNotEmpty) {
            full.write(reasoning);
            onDelta(reasoning);
          }
          if (content.isNotEmpty) {
            full.write(content);
            onDelta(content);
          }
        } catch (_) {}
      }
      return full.toString();
    } catch (e) {
      return jsonEncode({'finish': true, 'message': 'ERROR: 网络异常: $e'});
    } finally {
      client.close();
    }
  }

  /// 多模态调用：附加本地图片（base64），用于图片分析
  static Future<String> analyzeImage(
    String prompt,
    String imagePath, {
    String? apiKey,
    String? baseUrl,
    String? model,
  }) async {
    final cfg = AppConfig.instance;
    final key = apiKey ?? (cfg.multimodalApiKey.isNotEmpty ? cfg.multimodalApiKey : cfg.apiKey);
    final url = baseUrl ?? (cfg.multimodalBaseUrl.isNotEmpty ? cfg.multimodalBaseUrl : cfg.baseUrl);
    final mdl = model ?? (cfg.multimodalModel.isNotEmpty ? cfg.multimodalModel : cfg.model);

    if (key.isEmpty) {
      return 'ERROR: 未配置 API Key，无法分析图片';
    }
    final file = File(imagePath);
    if (!file.existsSync()) {
      return 'ERROR: 图片文件不存在: $imagePath';
    }
    final bytes = await file.readAsBytes();
    final base64 = base64Encode(bytes);
    final ext = imagePath.split('.').last.toLowerCase();
    final mime = ext == 'png' ? 'image/png' : 'image/jpeg';

    final messages = [
      {
        'role': 'user',
        'content': [
          {'type': 'text', 'text': prompt},
          {
            'type': 'image_url',
            'image_url': {'url': 'data:$mime;base64,$base64'}
          },
        ]
      }
    ];

    final payload = {
      'model': mdl,
      'messages': messages,
      'max_tokens': cfg.maxTokens,
    };

    final uri = _buildUri(url, '/chat/completions');
    try {
      final resp = await http
          .post(
            uri,
            headers: {
              'Authorization': 'Bearer $key',
              'Content-Type': 'application/json',
            },
            body: jsonEncode(payload),
          )
          .timeout(_timeout);
      if (resp.statusCode != 200) {
        return 'ERROR: 图片分析失败 HTTP ${resp.statusCode}: ${resp.body.length > 200 ? resp.body.substring(0, 200) : resp.body}';
      }
      final data = jsonDecode(utf8.decode(resp.bodyBytes));
      final choice = (data['choices'] as List?)?[0];
      final content = choice?['message']?['content']?.toString() ?? '';
      if (content.isEmpty) {
        return 'ERROR: 图片分析无返回内容';
      }
      return content;
    } catch (e) {
      return 'ERROR: 网络异常: $e';
    }
  }

  static Uri _buildUri(String baseUrl, String path) {
    var url = baseUrl.trim();
    if (url.endsWith('/')) url = url.substring(0, url.length - 1);
    return Uri.parse('$url$path');
  }
}