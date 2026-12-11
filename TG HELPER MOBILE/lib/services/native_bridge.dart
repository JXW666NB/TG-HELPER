import 'package:flutter/services.dart';

/// 原生能力桥接（无障碍 / 传感器 / 摄像头 / 语音 / 剪贴板）
class NativeBridge {
  static const MethodChannel _channel =
      MethodChannel('com.tgai.tg_helper_mobile/bridge');

  static void Function(bool connected)? onAccessibilityStatusChanged;
  static void Function(String text)? onBubbleSend; // 悬浮窗聊天面板发来的消息

  /// 初始化：监听原生事件
  static void init() {
    _channel.setMethodCallHandler((call) async {
      if (call.method == 'onAccessibilityStatusChanged') {
        onAccessibilityStatusChanged?.call(call.arguments == true);
      } else if (call.method == 'onBubbleSend') {
        onBubbleSend?.call(call.arguments?.toString() ?? '');
      }
      return null;
    });
  }

  // ===== 无障碍状态 =====
  static Future<bool> getAccessibilityStatus() async {
    try {
      return await _channel.invokeMethod('getAccessibilityStatus') == true;
    } catch (e) {
      return false;
    }
  }

  static Future<bool> openAccessibilitySettings() async {
    try {
      return await _channel.invokeMethod('openAccessibilitySettings') == true;
    } catch (e) {
      return false;
    }
  }

  // ===== UI 自动化 =====
  static Future<String> dumpUiTree() async =>
      await _invokeString('dumpUiTree');

  static Future<String> click({String? text, int? x, int? y, bool exact = false}) =>
      _invokeString('click', {'text': text, 'x': x, 'y': y, 'exact': exact});

  /// 长按：text 为控件名称（系统自动找中心坐标），或 x/y 坐标兜底
  static Future<String> longPress({String? text, int? x, int? y, int duration = 800}) =>
      _invokeString('longPress',
          {'text': text, 'x': x, 'y': y, 'duration': duration});

  /// 滑动：direction 为方向（up/down/left/right，系统自动算坐标），或自定义 x1,y1,x2,y2
  static Future<String> swipe(
          {String? direction,
          int? x1,
          int? y1,
          int? x2,
          int? y2,
          int duration = 300}) =>
      _invokeString('swipe', {
        'direction': direction,
        'x1': x1,
        'y1': y1,
        'x2': x2,
        'y2': y2,
        'duration': duration
      });

  static Future<String> scroll(String direction) =>
      _invokeString('scroll', {'direction': direction});

  /// 输入文字：系统自动找输入框→聚焦→输入。target 可选指定输入框名称
  static Future<String> inputText(String text, {String? target}) =>
      _invokeString('inputText', {'text': text, 'target': target});

  static Future<String> globalAction(String action) =>
      _invokeString('globalAction', {'action': action});

  static Future<String> getForegroundApp() async =>
      await _invokeString('getForegroundApp');

  static Future<List<String>> getAppList() async {
    try {
      final result = await _channel.invokeMethod('getAppList');
      if (result is List) return result.cast<String>();
    } catch (e) {}
    return [];
  }

  static Future<String> openApp(String packageName) =>
      _invokeString('openApp', {'packageName': packageName});

  static Future<String> openUrl(String url) =>
      _invokeString('openUrl', {'url': url});

  /// 后台运行中的应用包名（尽力而为）
  static Future<List<String>> getRunningApps() async {
    try {
      final result = await _channel.invokeMethod('getRunningApps');
      if (result is List) return result.cast<String>();
    } catch (e) {}
    return [];
  }

  /// 打开系统设置页（wifi/bluetooth/display/sound/battery/apps/security 等）
  static Future<String> openSystemSetting(String setting) =>
      _invokeString('openSystemSetting', {'setting': setting});

  /// 系统硬件操作（类似 CMD 指令）：亮度/自动亮度/手电筒/音量/铃声/拨号/蓝牙/WiFi/快捷面板
  static Future<String> systemAction(String action, String value) =>
      _invokeString('systemAction', {'action': action, 'value': value});

  /// 是否已授权「修改系统设置」（亮度/自动亮度需要）
  static Future<bool> hasWriteSettingsPermission() async {
    try {
      return await _channel.invokeMethod('hasWriteSettingsPermission') == true;
    } catch (e) {
      return false;
    }
  }

  /// 打开「修改系统设置」授权页
  static Future<bool> requestWriteSettingsPermission() async {
    try {
      return await _channel.invokeMethod('requestWriteSettingsPermission') == true;
    } catch (e) {
      return false;
    }
  }

  // ===== AI 任务状态悬浮胶囊 =====
  static Future<bool> hasOverlayPermission() async {
    try {
      return await _channel.invokeMethod('hasOverlayPermission') == true;
    } catch (e) {
      return false;
    }
  }

  static Future<bool> requestOverlayPermission() async {
    try {
      return await _channel.invokeMethod('requestOverlayPermission') == true;
    } catch (e) {
      return false;
    }
  }

  static Future<String> showTaskStatus(String text) =>
      _invokeString('showTaskStatus', {'text': text});

  static Future<String> updateTaskStatus(String text) =>
      _invokeString('updateTaskStatus', {'text': text});

  static Future<String> hideTaskStatus() async =>
      await _invokeString('hideTaskStatus');

  /// 退到桌面（悬浮窗模式：让用户看到 AI 在手机上操作）
  static Future<String> minimizeApp() async =>
      await _invokeString('minimizeApp');

  // ===== 悬浮窗聊天面板 =====
  /// 追加/更新悬浮窗聊天面板消息（流式增量自动合并）
  static Future<String> bubbleAddMessage(String role, String text) =>
      _invokeString('bubbleAddMessage', {'role': role, 'text': text});

  /// 清空悬浮窗聊天面板消息
  static Future<String> bubbleClear() async =>
      await _invokeString('bubbleClear');

  // ===== 文件分享（记忆导出等） =====
  static Future<String> shareFile(
          {required String title,
          required String fileName,
          required String content}) =>
      _invokeString('shareFile',
          {'title': title, 'fileName': fileName, 'content': content});

  // ===== 截图 =====
  static Future<String> takeScreenshot() async =>
      await _invokeString('takeScreenshot');

  /// 截图 + 离线 OCR：识别屏幕文字及坐标（自绘界面兜底）
  static Future<String> ocrScreenshot() async =>
      await _invokeString('ocrScreenshot');

  /// 一键 OCR 识别 + 点击：AI 只传文字，系统自动截图→OCR→找坐标→点击
  static Future<String> ocrClick(String text) =>
      _invokeString('ocrClick', {'text': text});

  // ===== 传感器 / 设备信息 =====
  static Future<String> getAllSensors() async =>
      await _invokeString('getAllSensors');

  static Future<String> getSensor(String name) =>
      _invokeString('getSensor', {'name': name});

  static Future<String> getBattery() async => await _invokeString('getBattery');

  static Future<String> getDeviceInfo() async =>
      await _invokeString('getDeviceInfo');

  /// 获取设备名称（品牌 + 型号，如 "Xiaomi Redmi Pad Pro"），用于电脑端设备标识
  static Future<String> getDeviceName() async =>
      await _invokeString('getDeviceName');

  // ===== 摄像头 =====
  static Future<String> takePhoto({bool front = false}) =>
      _invokeString('takePhoto', {'front': front});

  // ===== 语音 =====
  static Future<String> speak(String text) =>
      _invokeString('speak', {'text': text});

  static Future<String> stopSpeaking() async => await _invokeString('stopSpeaking');

  static Future<String> startListening() async =>
      await _invokeString('startListening');

  static Future<String> stopListening() async =>
      await _invokeString('stopListening');

  // ===== 剪贴板 =====
  static Future<String> getClipboard() async =>
      await _invokeString('getClipboard');

  static Future<bool> setClipboard(String text) async {
    try {
      return await _channel.invokeMethod('setClipboard', {'text': text}) == true;
    } catch (e) {
      return false;
    }
  }

  // ===== 通知 / 悬浮面板（电脑任务完成等） =====
  /// 发一条系统通知（App 在后台时告知用户），点击打开 App
  static Future<bool> postNotification(String title, String body) async {
    try {
      return await _channel.invokeMethod(
              'postNotification', {'title': title, 'body': body}) ==
          true;
    } catch (e) {
      return false;
    }
  }

  /// 往悬浮窗聊天面板追加一条 assistant 消息（后台任务完成也能在小窗看到）
  static Future<bool> addTaskPanelMessage(String text) async {
    try {
      return await _channel
              .invokeMethod('addTaskPanelMessage', {'text': text}) ==
          true;
    } catch (e) {
      return false;
    }
  }

  /// 把 TG HELPER 拉回前台（AI 完成任务后返回 App 界面）
  static Future<bool> bringToFront() async {
    try {
      return await _channel.invokeMethod('bringToFront') == true;
    } catch (e) {
      return false;
    }
  }

  static Future<String> _invokeString(String method, [Map? args]) async {
    try {
      final result = await _channel.invokeMethod(method, args);
      return result?.toString() ?? '';
    } catch (e) {
      return 'ERROR: 原生调用失败: $e';
    }
  }
}