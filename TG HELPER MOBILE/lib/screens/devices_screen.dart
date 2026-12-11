import 'package:flutter/material.dart';

import '../services/iot_service.dart';

/// IoT 设备管理界面
class DevicesScreen extends StatefulWidget {
  const DevicesScreen({super.key});

  @override
  State<DevicesScreen> createState() => _DevicesScreenState();
}

class _DevicesScreenState extends State<DevicesScreen> {
  final _nameCtrl = TextEditingController();
  final _hostCtrl = TextEditingController();
  final _topicCtrl = TextEditingController();
  final _onMsgCtrl = TextEditingController(text: 'ON');
  final _offMsgCtrl = TextEditingController(text: 'OFF');
  final _presetsCtrl = TextEditingController();

  String _protocol = 'mqtt';
  String _deviceType = 'bool';
  int _port = 1883;
  String _busy = '';

  @override
  void initState() {
    super.initState();
    _protocolChanged('mqtt');
  }

  void _protocolChanged(String p) {
    setState(() {
      _protocol = p;
      _port = p == 'mqtt' ? 1883 : (p == 'tcp' ? 9090 : 9090);
    });
  }

  Future<void> _addDevice() async {
    final name = _nameCtrl.text.trim();
    final host = _hostCtrl.text.trim();
    if (name.isEmpty || host.isEmpty) {
      _showSnack('设备名称和地址不能为空');
      return;
    }
    final device = IotDevice(
      name: name,
      deviceType: _deviceType,
      protocol: _protocol,
      host: host,
      port: _port,
      topic: _topicCtrl.text.trim().isEmpty ? null : _topicCtrl.text.trim(),
      onMsg: _onMsgCtrl.text.trim().isEmpty ? 'ON' : _onMsgCtrl.text.trim(),
      offMsg: _offMsgCtrl.text.trim().isEmpty ? 'OFF' : _offMsgCtrl.text.trim(),
      presets: _presetsCtrl.text
          .split(',')
          .map((e) => e.trim())
          .where((e) => e.isNotEmpty)
          .toList(),
    );
    final result = await IotService.instance.addDevice(device);
    _showSnack(result);
    if (result.startsWith('SUCCESS')) {
      _nameCtrl.clear();
      _hostCtrl.clear();
      _topicCtrl.clear();
    }
    setState(() {});
  }

  Future<void> _remove(String name) async {
    final result = await IotService.instance.removeDevice(name);
    _showSnack(result);
    setState(() {});
  }

  Future<void> _control(String name, String command) async {
    setState(() => _busy = '正在控制 $name…');
    final result = await IotService.instance.sendCommand(name, command);
    setState(() => _busy = '');
    _showSnack(result);
  }

  void _showSnack(String msg) {
    if (!mounted) return;
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(msg)));
  }

  @override
  void dispose() {
    _nameCtrl.dispose();
    _hostCtrl.dispose();
    _topicCtrl.dispose();
    _onMsgCtrl.dispose();
    _offMsgCtrl.dispose();
    _presetsCtrl.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final devices = IotService.instance.devices;
    return Scaffold(
      appBar: AppBar(title: const Text('IoT 设备')),
      body: Center(
        child: ConstrainedBox(
          constraints: const BoxConstraints(maxWidth: 760),
          child: ListView(
            padding: const EdgeInsets.all(16),
            children: [
              if (_busy.isNotEmpty)
                Padding(
                  padding: const EdgeInsets.only(bottom: 8),
                  child: Text(_busy, style: const TextStyle(color: Colors.blueAccent)),
                ),
              // ===== 设备列表 =====
              if (devices.isEmpty)
                const Padding(
                  padding: EdgeInsets.all(24),
                  child: Center(
                    child: Text('暂无设备，请先添加', style: TextStyle(color: Colors.grey)),
                  ),
                )
              else
                ...devices.map((d) => Card(
                      margin: const EdgeInsets.only(bottom: 8),
                      child: Padding(
                        padding: const EdgeInsets.all(12),
                        child: Column(
                          crossAxisAlignment: CrossAxisAlignment.start,
                          children: [
                            Row(
                              children: [
                                const Icon(Icons.devices, color: Color(0xFF4A90D9)),
                                const SizedBox(width: 8),
                                Expanded(
                                  child: Text(d.name,
                                      style: const TextStyle(fontWeight: FontWeight.bold)),
                                ),
                                IconButton(
                                  icon: const Icon(Icons.delete_outline,
                                      color: Colors.redAccent, size: 20),
                                  onPressed: () => _remove(d.name),
                                ),
                              ],
                            ),
                            Text(
                              '${d.deviceType} · ${d.protocol.toUpperCase()} · ${d.host}:${d.port}'
                              '${d.topic != null ? ' · ${d.topic}' : ''}',
                              style: const TextStyle(fontSize: 12, color: Colors.grey),
                            ),
                            const SizedBox(height: 8),
                            Wrap(
                              spacing: 8,
                              children: [
                                if (d.deviceType == 'bool') ...[
                                  FilledButton.tonal(
                                    onPressed: () => _control(d.name, 'on'),
                                    child: const Text('开'),
                                  ),
                                  FilledButton.tonal(
                                    onPressed: () => _control(d.name, 'off'),
                                    child: const Text('关'),
                                  ),
                                ],
                                ...d.presets.map((p) => OutlinedButton(
                                      onPressed: () => _control(d.name, p),
                                      child: Text(p),
                                    )),
                              ],
                            ),
                          ],
                        ),
                      ),
                    )),

              const Divider(height: 32),

              // ===== 添加设备表单 =====
              _sectionTitle('添加设备'),
              TextField(
                controller: _nameCtrl,
                decoration: const InputDecoration(labelText: '设备名称'),
              ),
              const SizedBox(height: 10),
              DropdownButtonFormField<String>(
                value: _protocol,
                decoration: const InputDecoration(labelText: '协议'),
                items: const [
                  DropdownMenuItem(value: 'mqtt', child: Text('MQTT')),
                  DropdownMenuItem(value: 'tcp', child: Text('TCP')),
                  DropdownMenuItem(value: 'udp', child: Text('UDP')),
                ],
                onChanged: (v) {
                  if (v != null) _protocolChanged(v);
                },
              ),
              const SizedBox(height: 10),
              DropdownButtonFormField<String>(
                value: _deviceType,
                decoration: const InputDecoration(labelText: '设备类型'),
                items: const [
                  DropdownMenuItem(value: 'bool', child: Text('开关型（开/关）')),
                  DropdownMenuItem(value: 'complex', child: Text('复杂型（预设指令）')),
                ],
                onChanged: (v) => setState(() => _deviceType = v ?? 'bool'),
              ),
              const SizedBox(height: 10),
              TextField(
                controller: _hostCtrl,
                decoration: const InputDecoration(labelText: '设备 IP 地址'),
              ),
              const SizedBox(height: 10),
              TextField(
                controller: _topicCtrl,
                enabled: _protocol == 'mqtt',
                decoration: const InputDecoration(labelText: 'MQTT 主题（仅 MQTT）'),
              ),
              const SizedBox(height: 10),
              Row(
                children: [
                  Expanded(
                    child: TextField(
                      controller: _onMsgCtrl,
                      decoration: const InputDecoration(labelText: '开指令'),
                    ),
                  ),
                  const SizedBox(width: 10),
                  Expanded(
                    child: TextField(
                      controller: _offMsgCtrl,
                      decoration: const InputDecoration(labelText: '关指令'),
                    ),
                  ),
                ],
              ),
              const SizedBox(height: 10),
              TextField(
                controller: _presetsCtrl,
                decoration: const InputDecoration(
                    labelText: '预设指令（逗号分隔，如 风速1,风速2）'),
              ),
              const SizedBox(height: 16),
              FilledButton.icon(
                onPressed: _addDevice,
                icon: const Icon(Icons.add),
                label: const Text('添加设备'),
              ),
              const SizedBox(height: 24),
            ],
          ),
        ),
      ),
    );
  }

  Widget _sectionTitle(String title) {
    return Padding(
      padding: const EdgeInsets.only(bottom: 8),
      child: Text(title,
          style: const TextStyle(
              fontSize: 15, fontWeight: FontWeight.bold, color: Color(0xFF4A90D9))),
    );
  }
}