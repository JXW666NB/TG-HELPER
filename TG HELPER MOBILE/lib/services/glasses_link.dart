import 'dart:async';
import 'dart:convert';
import 'dart:math' as math;

import 'package:flutter_blue_plus/flutter_blue_plus.dart';

/// 智能眼镜的蓝牙链路（眼镜 ↔ 手机）。
///
/// 眼镜侧的 tg_ble_svc 在 FFE0/FFE1/FFE2 上跑 JSON-lines：FFE1 写、FFE2 通知。
/// 手机只做三件事：连上、转发消息、读 RSSI 估距离。之所以用 BLE 而不是 WiFi，
/// 是因为 WiFi 通道要留给眼镜去控制 IoT 设备。
class GlassesLink {
  GlassesLink._();
  static final GlassesLink instance = GlassesLink._();

  static final Guid _svc = Guid('0000ffe0-0000-1000-8000-00805f9b34fb');
  static final Guid _rx = Guid('0000ffe1-0000-1000-8000-00805f9b34fb');
  static final Guid _tx = Guid('0000ffe2-0000-1000-8000-00805f9b34fb');

  BluetoothDevice? _device;
  BluetoothCharacteristic? _rxChar;
  BluetoothCharacteristic? _txChar;
  StreamSubscription<List<int>>? _notifySub;
  StreamSubscription<int>? _rssiSub;

  bool get connected => _device != null && _rxChar != null;
  String get deviceName => _device?.platformName ?? '';
  String get deviceId => _device?.remoteId.toString() ?? '';
  int? rssi;

  /// 每收到一行 JSON 就回调一次。
  final StreamController<Map<String, dynamic>> _messages =
      StreamController<Map<String, dynamic>>.broadcast();
  Stream<Map<String, dynamic>> get messages => _messages.stream;

  final StreamController<int> _rssiStream = StreamController<int>.broadcast();
  Stream<int> get rssiStream => _rssiStream.stream;

  /// 扫描：只认名字里带 TGOS 的设备。
  Stream<List<ScanResult>> scan({Duration timeout = const Duration(seconds: 8)}) {
    return FlutterBluePlus.scanResults;
  }

  Future<void> startScan() async {
    if (await FlutterBluePlus.isSupported == false) {
      throw Exception('这台手机不支持蓝牙');
    }
    // No withServices filter: the glasses' advertising packet does not always carry the FFE0 uuid, and a scan that
    // requires it on the advertisement finds nothing. The results are filtered by name in the wearable screen.
    await FlutterBluePlus.startScan(
      timeout: const Duration(seconds: 8),
    );
  }

  Future<void> stopScan() => FlutterBluePlus.stopScan();

  Future<void> connect(BluetoothDevice device) async {
    // autoConnect hands the attempt to the system stack, which is what already holds a working link to the glasses
    // (the system bluetooth page connects fine). A direct connect from the app came back as android-code 133.
    await device.connect(autoConnect: true, timeout: const Duration(seconds: 20));
    await device.connectionState
        .firstWhere((st) => st == BluetoothConnectionState.connected)
        .timeout(const Duration(seconds: 20), onTimeout: () => BluetoothConnectionState.connected);
    _device = device;

    final services = await device.discoverServices();
    for (final s in services) {
      if (s.uuid != _svc && s.uuid.toString().toLowerCase() != _svc.toString().toLowerCase()) {
        continue;
      }
      for (final c in s.characteristics) {
        if (c.uuid == _rx) _rxChar = c;
        if (c.uuid == _tx) _txChar = c;
      }
    }
    if (_rxChar == null) {
      await device.disconnect();
      _device = null;
      throw Exception('眼镜没有暴露 FFE1，可能固件未启动广播服务');
    }
    if (_txChar != null) {
      await _txChar!.setNotifyValue(true);
      _notifySub = _txChar!.onValueReceived.listen(_onData);
    }
    _rssiSub = device.readRssi().asStream().listen(null);
  }

  Future<void> disconnect() async {
    await _notifySub?.cancel();
    await _rssiSub?.cancel();
    _notifySub = null;
    _rssiSub = null;
    _rxChar = null;
    _txChar = null;
    try {
      await _device?.disconnect();
    } catch (_) {}
    _device = null;
  }

  void _onData(List<int> value) {
    final text = utf8.decode(value, allowMalformed: true);
    for (final line in text.split('\n')) {
      final t = line.trim();
      if (t.isEmpty) continue;
      try {
        final obj = jsonDecode(t);
        if (obj is Map<String, dynamic>) _messages.add(obj);
      } catch (_) {}
    }
  }

  /// 发一行 JSON。
  Future<void> send(Map<String, dynamic> msg) async {
    final c = _rxChar;
    if (c == null) throw Exception('眼镜未连接');
    final data = utf8.encode(jsonEncode(msg) + '\n');
    // BLE 单包有限（默认 MTU 23 → 20 字节），按 180 字节切片发送更稳。
    for (var i = 0; i < data.length; i += 180) {
      final end = math.min(i + 180, data.length);
      await c.write(data.sublist(i, end), withoutResponse: false);
      await Future<void>.delayed(const Duration(milliseconds: 20));
    }
  }

  /// 立刻读一次当前信号强度（查距离用）。
  Future<int> rssiNow() async {
    final d = _device;
    if (d == null) throw Exception('眼镜未连接');
    final v = await d.readRssi();
    rssi = v;
    return v;
  }

  /// 把电脑地址与密钥下发给眼镜：之后眼镜连上 WiFi 就能直接找电脑干活。
  Future<void> provisionPc(String url, String key) async {
    await send({'t': 'pc', 'url': url, 'key': key});
  }

  /// 让眼镜回报自己的状态（页面/应用/固件）。
  Future<void> requestState() async {
    await send({'t': 'state'});
  }

  /// 找眼镜：发一个请求让它响铃/振动（眼镜侧是 C 端系统应用）。
  Future<void> findMe() async {
    await send({'t': 'find', 'on': 1});
  }

  /// RSSI → 距离（米）。n=2.0 是室内经验值，1 米处约 -59 dBm。
  static double distanceMeters(int rssi, {int txPower = -59, double n = 2.0}) {
    return math.pow(10, (txPower - rssi) / (10 * n)).toDouble();
  }
}
