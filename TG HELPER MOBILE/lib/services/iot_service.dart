import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:shared_preferences/shared_preferences.dart';
import 'package:mqtt_client/mqtt_client.dart';

/// IoT 设备
class IotDevice {
  final String name;
  final String deviceType; // bool / complex
  final String protocol; // mqtt / tcp / udp
  final String host;
  final int port;
  final String? topic;
  final String? username;
  final String? password;
  final String onMsg;
  final String offMsg;
  final List<String> presets;

  IotDevice({
    required this.name,
    required this.deviceType,
    required this.protocol,
    required this.host,
    required this.port,
    this.topic,
    this.username,
    this.password,
    this.onMsg = 'ON',
    this.offMsg = 'OFF',
    this.presets = const [],
  });

  factory IotDevice.fromJson(Map<String, dynamic> json) {
    return IotDevice(
      name: json['name'] as String,
      deviceType: json['device_type'] as String? ?? 'bool',
      protocol: json['protocol'] as String? ?? 'mqtt',
      host: json['host'] as String? ?? '',
      port: (json['port'] as num?)?.toInt() ?? 1883,
      topic: json['topic'] as String?,
      username: json['username'] as String?,
      password: json['password'] as String?,
      onMsg: json['on_msg'] as String? ?? 'ON',
      offMsg: json['off_msg'] as String? ?? 'OFF',
      presets: (json['presets'] as List?)?.cast<String>() ?? const [],
    );
  }

  Map<String, dynamic> toJson() => {
        'name': name,
        'device_type': deviceType,
        'protocol': protocol,
        'host': host,
        'port': port,
        'topic': topic,
        'username': username,
        'password': password,
        'on_msg': onMsg,
        'off_msg': offMsg,
        'presets': presets,
      };

  /// 将命令转换为实际发送内容（on/off → 对应报文，其他原样）
  String buildPayload(String command) {
    if (command == 'on' || command == 'ON' || command == '开') return onMsg;
    if (command == 'off' || command == 'OFF' || command == '关') return offMsg;
    return command;
  }
}

/// IoT 服务：MQTT / TCP / UDP 设备控制（与电脑版 IOT_manager 保持一致的设备模型）
class IotService {
  static final IotService instance = IotService._();

  IotService._();

  final List<IotDevice> _devices = [];
  MqttClient? _mqttClient;
  bool _mqttConnected = false;
  final Map<String, bool> _tcpReady = {};
  final Map<String, Socket> _tcpSockets = {};

  List<IotDevice> get devices => List.unmodifiable(_devices);

  Future<void> load() async {
    final prefs = await SharedPreferences.getInstance();
    final raw = prefs.getString('iot_devices');
    _devices.clear();
    if (raw != null && raw.isNotEmpty) {
      try {
        final list = jsonDecode(raw) as List;
        _devices.addAll(list.map((e) => IotDevice.fromJson(e as Map<String, dynamic>)));
      } catch (e) {}
    }
  }

  Future<void> _save() async {
    final prefs = await SharedPreferences.getInstance();
    await prefs.setString('iot_devices', jsonEncode(_devices.map((d) => d.toJson()).toList()));
  }

  Future<String> addDevice(IotDevice device) async {
    if (_devices.any((d) => d.name == device.name)) {
      return 'ERROR: 设备「${device.name}」已存在';
    }
    _devices.add(device);
    await _save();
    return 'SUCCESS: 已添加设备「${device.name}」';
  }

  Future<String> removeDevice(String name) async {
    final before = _devices.length;
    _devices.removeWhere((d) => d.name == name);
    await _save();
    return before != _devices.length
        ? 'SUCCESS: 已删除设备「$name」'
        : 'ERROR: 设备「$name」不存在';
  }

  String listDevices() {
    if (_devices.isEmpty) return '当前没有配置任何 IoT 设备';
    final sb = StringBuffer();
    sb.writeln('【IoT 设备列表】');
    for (final d in _devices) {
      sb.writeln('- ${d.name} (${d.deviceType}, ${d.protocol}, ${d.host}:${d.port})');
      if (d.presets.isNotEmpty) sb.writeln('  预设指令: ${d.presets.join(", ")}');
    }
    return sb.toString();
  }

  IotDevice? getDevice(String name) {
    for (final d in _devices) {
      if (d.name == name) return d;
    }
    return null;
  }

  /// 发送控制指令
  Future<String> sendCommand(String name, String command) async {
    final device = getDevice(name);
    if (device == null) return 'ERROR: 设备「$name」不存在';
    switch (device.protocol) {
      case 'mqtt':
        return await _sendMqtt(device, command);
      case 'tcp':
        return await _sendTcp(device, command);
      case 'udp':
        return await _sendUdp(device, command);
      default:
        return 'ERROR: 不支持的协议 ${device.protocol}';
    }
  }

  // ==================== MQTT ====================

  Future<String> _sendMqtt(IotDevice device, String command) async {
    try {
      if (!_mqttConnected || _mqttClient == null) {
        final client = MqttClient(device.host, 'tg_helper_mobile_${DateTime.now().millisecondsSinceEpoch}');
        client.logging(on: false);
        client.keepAlivePeriod = 30;
        var connMsg = MqttConnectMessage()
            .withClientIdentifier(client.clientIdentifier)
            .startClean()
            .withWillTopic('willtopic')
            .withWillMessage('bye')
            .withWillQos(MqttQos.atMostOnce);
        if (device.username != null && device.username!.isNotEmpty) {
          connMsg = connMsg.authenticateAs(device.username, device.password ?? '');
        }
        client.connectionMessage = connMsg;
        await client.connect().timeout(const Duration(seconds: 8));
        _mqttClient = client;
        _mqttConnected = true;
      }
      final topic = device.topic;
      if (topic == null || topic.isEmpty) return 'ERROR: MQTT 设备未配置 topic';
      final payload = device.buildPayload(command);
      final builder = MqttClientPayloadBuilder()..addString(payload);
      _mqttClient!.publishMessage(topic, MqttQos.atMostOnce, builder.payload!);
      return 'SUCCESS: 已向 ${device.name} 发送 MQTT 指令「$payload」($topic)';
    } catch (e) {
      _mqttConnected = false;
      return 'ERROR: MQTT 发送失败: $e';
    }
  }

  // ==================== TCP ====================

  Future<String> _sendTcp(IotDevice device, String command) async {
    try {
      Socket socket;
      if (_tcpSockets.containsKey(device.name) && _tcpReady[device.name] == true) {
        socket = _tcpSockets[device.name]!;
      } else {
        socket = await Socket.connect(device.host, device.port, timeout: const Duration(seconds: 8));
        socket.setOption(SocketOption.tcpNoDelay, true);
        _tcpSockets[device.name] = socket;
        _tcpReady[device.name] = true;
      }
      final payload = device.buildPayload(command);
      socket.add(utf8.encode('$payload\r\n'));
      return 'SUCCESS: 已通过 TCP 发送「$payload」到 ${device.name}';
    } catch (e) {
      _tcpReady[device.name] = false;
      return 'ERROR: TCP 发送失败: $e';
    }
  }

  // ==================== UDP ====================

  Future<String> _sendUdp(IotDevice device, String command) async {
    try {
      final socket = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      final payload = device.buildPayload(command);
      final data = utf8.encode(payload);
      socket.send(data, InternetAddress(device.host), device.port);
      await Future.delayed(const Duration(milliseconds: 200));
      socket.close();
      return 'SUCCESS: 已通过 UDP 发送「$payload」到 ${device.name}';
    } catch (e) {
      return 'ERROR: UDP 发送失败: $e';
    }
  }

  void dispose() {
    try {
      _mqttClient?.disconnect();
    } catch (e) {}
    for (final s in _tcpSockets.values) {
      try {
        s.close();
      } catch (e) {}
    }
    _tcpSockets.clear();
    _mqttConnected = false;
  }
}