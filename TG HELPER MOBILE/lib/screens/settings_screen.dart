import 'dart:async';

import 'package:flutter/material.dart';
import 'package:flutter/services.dart' show rootBundle;
import 'package:mobile_scanner/mobile_scanner.dart';

import '../app_config.dart';
import '../responsive.dart';
import '../services/memory_store.dart';
import '../services/native_bridge.dart';
import '../services/pc_bridge.dart';
import 'devices_screen.dart';
import 'memory_screen.dart';

/// 设置界面
class SettingsScreen extends StatefulWidget {
  const SettingsScreen({super.key});

  @override
  State<SettingsScreen> createState() => _SettingsScreenState();
}

class _SettingsScreenState extends State<SettingsScreen> {
  final _apiKeyCtrl = TextEditingController();
  final _baseUrlCtrl = TextEditingController();
  final _modelCtrl = TextEditingController();
  final _mmApiKeyCtrl = TextEditingController();
  final _mmBaseUrlCtrl = TextEditingController();
  final _mmModelCtrl = TextEditingController();
  final _pcUrlCtrl = TextEditingController();
  final _pcTokenCtrl = TextEditingController();
  final _pcPersonaCtrl = TextEditingController();

  double _temperature = 1.0;
  bool _mmEnabled = false;
  bool _thinkingEnabled = false;
  String _reasoningEffort = 'high';
  String _personality = 'TGAI';
  bool _pcAutoConfirm = true;
  bool _memorySyncEnabled = false;

  List<String> _personas = ['TGAI'];
  String _busyMessage = '';

  @override
  void initState() {
    super.initState();
    _load();
  }

  Future<void> _load() async {
    final cfg = AppConfig.instance;
    _apiKeyCtrl.text = cfg.apiKey;
    _baseUrlCtrl.text = cfg.baseUrl;
    _modelCtrl.text = cfg.model;
    _mmApiKeyCtrl.text = cfg.multimodalApiKey;
    _mmBaseUrlCtrl.text = cfg.multimodalBaseUrl;
    _mmModelCtrl.text = cfg.multimodalModel;
    _pcUrlCtrl.text = cfg.pcBridgeUrl;
    _pcTokenCtrl.text = cfg.pcBridgeToken;
    _pcPersonaCtrl.text = cfg.pcPersona;
    _temperature = cfg.temperature;
    _mmEnabled = cfg.multimodalEnabled;
    _thinkingEnabled = cfg.thinkingEnabled;
    _reasoningEffort = cfg.reasoningEffort;
    _personality = cfg.personality;
    _pcAutoConfirm = cfg.pcAutoConfirm;
    _memorySyncEnabled = cfg.memorySyncEnabled;

    // 加载可用人格（内置资源）
    final assets = [
      'TGAI',
      '塔戈',
      '艾依',
      '莲藕LL',
      '水鱼PyLab',
    ];
    final available = <String>[];
    for (final name in assets) {
      try {
        await rootBundle.loadString('assets/personas/$name.txt');
        available.add(name);
      } catch (e) {
        if (name == 'TGAI') available.add(name);
      }
    }
    setState(() => _personas = available);
  }

  Future<void> _save() async {
    final cfg = AppConfig.instance;
    cfg.apiKey = _apiKeyCtrl.text.trim();
    cfg.baseUrl = _baseUrlCtrl.text.trim();
    cfg.model = _modelCtrl.text.trim();
    cfg.multimodalApiKey = _mmApiKeyCtrl.text.trim();
    cfg.multimodalBaseUrl = _mmBaseUrlCtrl.text.trim();
    cfg.multimodalModel = _mmModelCtrl.text.trim();
    cfg.pcBridgeUrl = _pcUrlCtrl.text.trim();
    cfg.pcBridgeToken = _pcTokenCtrl.text.trim();
    cfg.pcPersona = _pcPersonaCtrl.text.trim().isEmpty ? 'TGAI' : _pcPersonaCtrl.text.trim();
    cfg.temperature = _temperature;
    cfg.multimodalEnabled = _mmEnabled;
    cfg.thinkingEnabled = _thinkingEnabled;
    cfg.reasoningEffort = _reasoningEffort;
    cfg.personality = _personality;
    cfg.pcAutoConfirm = _pcAutoConfirm;
    cfg.memorySyncEnabled = _memorySyncEnabled;
    await cfg.save();
    if (!mounted) return;
    ScaffoldMessenger.of(context).showSnackBar(
        const SnackBar(content: Text('✅ 设置已保存')));
  }

  Future<void> _testPcConnection() async {
    await _save();
    setState(() => _busyMessage = '正在连接电脑…');
    final result = await PcBridge.instance.testConnection();
    if (!mounted) return;
    setState(() => _busyMessage = '');
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(result)));
  }

  /// 扫码连接电脑：扫描 PC 端显示的二维码（http://IP:port?key=TOKEN）自动填入地址与令牌
  Future<void> _scanConnect() async {
    final raw = await Navigator.push<String>(
      context,
      MaterialPageRoute(builder: (_) => const _PcScanPage()),
    );
    if (raw == null || !mounted) return;
    try {
      final uri = Uri.parse(raw.trim());
      if (uri.host.isEmpty) throw const FormatException('缺少主机地址');
      final url = '${uri.scheme}://${uri.host}:${uri.port}';
      final key = uri.queryParameters['key'] ?? '';
      _pcUrlCtrl.text = url;
      _pcTokenCtrl.text = key;
      setState(() {});
      ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('已识别电脑地址，正在测试连接…')));
      await _testPcConnection();
    } catch (e) {
      if (!mounted) return;
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text('二维码内容无效: $raw')));
    }
  }

  /// 搜索局域网内的 TG HELPER 电脑 → 输入验证码连接（无需摄像头扫码）
  Future<void> _searchAndPairPc() async {
    setState(() => _busyMessage = '正在搜索局域网内的电脑…');
    final pcs = await PcBridge.discoverPcs();
    if (!mounted) return;
    setState(() => _busyMessage = '');
    if (pcs.isEmpty) {
      ScaffoldMessenger.of(context).showSnackBar(const SnackBar(
          content: Text('未发现电脑。请确认电脑已开启桥接服务，且与手机在同一网络')));
      return;
    }
    // 选择电脑
    final selected = await showDialog<String>(
      context: context,
      builder: (context) => SimpleDialog(
        title: const Text('选择要连接的电脑'),
        children: [
          for (final pc in pcs)
            SimpleDialogOption(
              onPressed: () => Navigator.pop(context, pc['ip']),
              child: Text('${pc['name']}   (${pc['ip']})'),
            ),
        ],
      ),
    );
    if (selected == null || !mounted) return;
    // 输入验证码
    final codeCtrl = TextEditingController();
    final code = await showDialog<String>(
      context: context,
      builder: (context) => AlertDialog(
        title: const Text('输入配对验证码'),
        content: TextField(
          controller: codeCtrl,
          keyboardType: TextInputType.number,
          decoration: const InputDecoration(
              hintText: '电脑 GUI『手机桥接』中显示的 6 位验证码'),
        ),
        actions: [
          TextButton(
              onPressed: () => Navigator.pop(context),
              child: const Text('取消')),
          TextButton(
              onPressed: () => Navigator.pop(context, codeCtrl.text.trim()),
              child: const Text('连接')),
        ],
      ),
    );
    codeCtrl.dispose();
    if (code == null || code.isEmpty || !mounted) return;
    setState(() => _busyMessage = '正在验证配对码…');
    final result = await PcBridge.instance.pairWithCode(selected, code);
    if (!mounted) return;
    setState(() => _busyMessage = '');
    if (result['success'] == true) {
      final data = result['data'] as Map<String, dynamic>? ?? {};
      _pcUrlCtrl.text =
          data['url']?.toString() ?? 'http://$selected:5001';
      _pcTokenCtrl.text = data['key']?.toString() ?? '';
      setState(() {});
      ScaffoldMessenger.of(context).showSnackBar(
          const SnackBar(content: Text('配对成功，正在测试连接…')));
      await _testPcConnection();
    } else {
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text('配对失败: ${result['error']}')));
    }
  }

  Future<void> _syncMemory() async {
    await _save();
    setState(() => _busyMessage = '正在同步记忆…');
    final local = await MemoryStore.instance.exportLongTerm(AppConfig.instance.memoryPersona);
    final push = await PcBridge.instance.pushMemory(local);
    final pull = await PcBridge.instance.pullMemory();
    if (!mounted) return;
    setState(() => _busyMessage = '');
    ScaffoldMessenger.of(context)
        .showSnackBar(SnackBar(content: Text('$push\n$pull')));
  }

  Future<void> _clearChat() async {
    await MemoryStore.instance.clearConversation(AppConfig.instance.memoryPersona);
    if (!mounted) return;
    ScaffoldMessenger.of(context)
        .showSnackBar(const SnackBar(content: Text('已清除当前人格的对话记录')));
  }

  @override
  void dispose() {
    _apiKeyCtrl.dispose();
    _baseUrlCtrl.dispose();
    _modelCtrl.dispose();
    _mmApiKeyCtrl.dispose();
    _mmBaseUrlCtrl.dispose();
    _mmModelCtrl.dispose();
    _pcUrlCtrl.dispose();
    _pcTokenCtrl.dispose();
    _pcPersonaCtrl.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('设置')),
      body: Center(
        child: ConstrainedBox(
          constraints: BoxConstraints(maxWidth: Responsive.maxContentWidth(context)),
          child: ListView(
            padding: const EdgeInsets.all(16),
            children: [
              if (_busyMessage.isNotEmpty)
                Padding(
                  padding: const EdgeInsets.only(bottom: 12),
                  child: Row(
                    children: [
                      const SizedBox(
                          width: 16, height: 16,
                          child: CircularProgressIndicator(strokeWidth: 2)),
                      const SizedBox(width: 8),
                      Text(_busyMessage),
                    ],
                  ),
                ),

              _sectionTitle('功能'),
              _entryTile(
                icon: Icons.memory_outlined,
                title: '记忆管理',
                subtitle: '查看/添加/删除长期记忆，导入导出记忆 JSON',
                onTap: () => Navigator.push(context,
                    MaterialPageRoute(builder: (_) => const MemoryScreen())),
              ),
              _entryTile(
                icon: Icons.devices_outlined,
                title: 'IoT 设备',
                subtitle: '管理智能家居设备（MQTT/TCP/UDP）',
                onTap: () => Navigator.push(context,
                    MaterialPageRoute(builder: (_) => const DevicesScreen())),
              ),

              const Divider(height: 32),

              _sectionTitle('AI 主配置'),
              _buildTextField(_apiKeyCtrl, 'API Key', obscure: true),
              _buildTextField(_baseUrlCtrl, 'Base URL', hint: 'https://api.moonshot.cn/v1'),
              _buildTextField(_modelCtrl, '模型名称', hint: 'kimi-k2.5'),
              ListTile(
                contentPadding: EdgeInsets.zero,
                title: const Text('温度'),
                subtitle: Slider(
                  value: _temperature,
                  min: 0,
                  max: 2,
                  divisions: 40,
                  label: _temperature.toStringAsFixed(1),
                  onChanged: (v) => setState(() => _temperature = v),
                ),
              ),

              const Divider(height: 32),

              _sectionTitle('深度思考'),
              SwitchListTile(
                contentPadding: EdgeInsets.zero,
                title: const Text('启用深度思考模式'),
                subtitle: const Text('适用于支持 thinking 的模型（如 DeepSeek）'),
                value: _thinkingEnabled,
                onChanged: (v) => setState(() => _thinkingEnabled = v),
              ),
              if (_thinkingEnabled)
                DropdownButtonFormField<String>(
                  value: _reasoningEffort,
                  decoration: const InputDecoration(labelText: '推理强度'),
                  items: ['low', 'medium', 'high', 'max']
                      .map((e) => DropdownMenuItem(value: e, child: Text(e)))
                      .toList(),
                  onChanged: (v) => setState(() => _reasoningEffort = v ?? 'high'),
                ),

              const Divider(height: 32),

              _sectionTitle('人格'),
              DropdownButtonFormField<String>(
                value: _personality,
                decoration: const InputDecoration(labelText: '当前人格'),
                items: _personas
                    .map((e) => DropdownMenuItem(value: e, child: Text(e)))
                    .toList(),
                onChanged: (v) {
                  if (v != null) setState(() => _personality = v);
                },
              ),

              const Divider(height: 32),

              _sectionTitle('图片分析（多模态）'),
              SwitchListTile(
                contentPadding: EdgeInsets.zero,
                title: const Text('启用多模态图片分析'),
                subtitle: const Text('用于 analyze_image 分析截图/照片'),
                value: _mmEnabled,
                onChanged: (v) => setState(() => _mmEnabled = v),
              ),
              if (_mmEnabled) ...[
                _buildTextField(_mmApiKeyCtrl, '多模态 API Key', obscure: true),
                _buildTextField(_mmBaseUrlCtrl, '多模态 Base URL'),
                _buildTextField(_mmModelCtrl, '多模态模型名称'),
              ],

              const Divider(height: 32),

              _sectionTitle('电脑协作'),
              FilledButton.icon(
                onPressed: _scanConnect,
                icon: const Icon(Icons.qr_code_scanner),
                label: const Text('扫码连接电脑'),
                style: FilledButton.styleFrom(
                    backgroundColor: const Color(0xFF1A1A1A)),
              ),
              const SizedBox(height: 6),
              OutlinedButton.icon(
                onPressed: _searchAndPairPc,
                icon: const Icon(Icons.wifi_tethering),
                label: const Text('搜索电脑（输验证码连接，免扫码）'),
              ),
              const SizedBox(height: 6),
              const Text(
                '在电脑上运行 TG HELPER 桥接服务后：扫码连接（需摄像头），或搜索电脑后输入电脑 GUI 显示的验证码',
                style: TextStyle(fontSize: 12, color: Color(0xFF888888)),
              ),
              const SizedBox(height: 10),
              _buildTextField(_pcUrlCtrl, '电脑地址', hint: 'http://192.168.1.100:5001'),
              _buildTextField(_pcTokenCtrl, '配对令牌（TG_API_KEY）', obscure: true),
              _buildTextField(_pcPersonaCtrl, '电脑端使用的人格', hint: 'TGAI'),
              SwitchListTile(
                contentPadding: EdgeInsets.zero,
                title: const Text('远程任务自动确认危险操作'),
                subtitle: const Text('关闭后，电脑端危险操作（删除文件等）将被拒绝'),
                value: _pcAutoConfirm,
                onChanged: (v) => setState(() => _pcAutoConfirm = v),
              ),
              Row(
                children: [
                  Expanded(
                    child: FilledButton.icon(
                      onPressed: _testPcConnection,
                      icon: const Icon(Icons.cable),
                      label: const Text('测试连接'),
                    ),
                  ),
                ],
              ),
              const SizedBox(height: 8),

              _sectionTitle('记忆互通'),
              SwitchListTile(
                contentPadding: EdgeInsets.zero,
                title: const Text('启用记忆同步'),
                subtitle: const Text('手机与电脑之间同步长期记忆'),
                value: _memorySyncEnabled,
                onChanged: (v) => setState(() => _memorySyncEnabled = v),
              ),
              FilledButton.icon(
                onPressed: _syncMemory,
                icon: const Icon(Icons.sync),
                label: const Text('立即同步记忆'),
              ),

              const Divider(height: 32),

              _sectionTitle('无障碍服务'),
              const ListTile(
                contentPadding: EdgeInsets.zero,
                leading: Icon(Icons.info_outline),
                title: Text('AI 需要无障碍服务才能操作手机'),
                subtitle: Text('开启后可读取控件位置、执行点击/滑动/输入。所有数据仅在本机处理。'),
              ),
              OutlinedButton.icon(
                onPressed: () => NativeBridge.openAccessibilitySettings(),
                icon: const Icon(Icons.accessibility_new),
                label: const Text('开启无障碍服务'),
              ),

              const Divider(height: 32),

              _sectionTitle('悬浮窗权限'),
              const ListTile(
                contentPadding: EdgeInsets.zero,
                leading: Icon(Icons.info_outline),
                title: Text('AI 执行任务时以顶部胶囊显示状态'),
                subtitle: Text('任务启动后自动进入悬浮窗模式：退到桌面显示 AI 操作，点击胶囊可返回 App。需「显示在其他应用上层」权限。'),
              ),
              OutlinedButton.icon(
                onPressed: () => NativeBridge.requestOverlayPermission(),
                icon: const Icon(Icons.picture_in_picture_alt),
                label: const Text('开启悬浮窗权限'),
              ),

              const Divider(height: 32),

              _sectionTitle('系统控制权限'),
              const ListTile(
                contentPadding: EdgeInsets.zero,
                leading: Icon(Icons.info_outline),
                title: Text('AI 硬件操作指令（sys_action）'),
                subtitle: Text('调亮度/自动亮度/手电筒/音量/静音/拨号/蓝牙/WiFi/快捷面板。亮度相关需要「修改系统设置」权限，手电筒需要相机权限。'),
              ),
              OutlinedButton.icon(
                onPressed: () => NativeBridge.requestWriteSettingsPermission(),
                icon: const Icon(Icons.settings_brightness),
                label: const Text('开启修改系统设置权限'),
              ),

              const Divider(height: 32),

              OutlinedButton.icon(
                onPressed: _clearChat,
                icon: const Icon(Icons.delete_sweep),
                label: const Text('清除当前人格的对话记录'),
              ),
              const SizedBox(height: 16),

              FilledButton(
                onPressed: _save,
                style: FilledButton.styleFrom(
                  padding: const EdgeInsets.symmetric(vertical: 14),
                ),
                child: const Text('保存设置'),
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
      padding: const EdgeInsets.only(top: 8, bottom: 8),
      child: Text(title,
          style: const TextStyle(
              fontSize: 15, fontWeight: FontWeight.bold, color: Color(0xFF4A90D9))),
    );
  }

  /// 二级菜单入口
  Widget _entryTile({
    required IconData icon,
    required String title,
    required String subtitle,
    required VoidCallback onTap,
  }) {
    return Container(
      margin: const EdgeInsets.only(bottom: 8),
      decoration: BoxDecoration(
        color: Colors.white,
        borderRadius: BorderRadius.circular(10),
        border: Border.all(color: const Color(0xFFE0E0E0)),
      ),
      child: ListTile(
        contentPadding: const EdgeInsets.symmetric(horizontal: 14, vertical: 2),
        leading: Icon(icon, color: const Color(0xFF1A1A1A), size: 22),
        title: Text(title,
            style: const TextStyle(
                fontSize: 14.5, fontWeight: FontWeight.w600, color: Color(0xFF1A1A1A))),
        subtitle: Text(subtitle,
            style: const TextStyle(fontSize: 12, color: Color(0xFF888888))),
        trailing: const Icon(Icons.chevron_right,
            size: 20, color: Color(0xFFBBBBBB)),
        onTap: onTap,
      ),
    );
  }

  Widget _buildTextField(TextEditingController ctrl, String label,
      {bool obscure = false, String? hint}) {
    return Padding(
      padding: const EdgeInsets.only(bottom: 12),
      child: TextField(
        controller: ctrl,
        obscureText: obscure,
        decoration: InputDecoration(labelText: label, hintText: hint ?? ''),
      ),
    );
  }
}

/// 扫码连接电脑页面：扫描 PC 端二维码（http://IP:port?key=TOKEN）
class _PcScanPage extends StatefulWidget {
  const _PcScanPage();

  @override
  State<_PcScanPage> createState() => _PcScanPageState();
}

class _PcScanPageState extends State<_PcScanPage> {
  final MobileScannerController _controller = MobileScannerController();
  StreamSubscription<BarcodeCapture>? _sub;
  bool _handled = false;

  @override
  void initState() {
    super.initState();
    // mobile_scanner 5.x：通过 controller.barcodes 流监听扫码结果
    _sub = _controller.barcodes.listen(_onDetect);
    _controller.start();
  }

  @override
  void dispose() {
    _sub?.cancel();
    _controller.dispose();
    super.dispose();
  }

  void _onDetect(BarcodeCapture capture) {
    if (_handled || !mounted) return;
    for (final b in capture.barcodes) {
      final raw = b.rawValue;
      // 只接受 http(s) 链接（TG HELPER 电脑桥接地址），忽略其他二维码
      if (raw != null &&
          (raw.startsWith('http://') || raw.startsWith('https://'))) {
        _handled = true;
        Navigator.pop(context, raw);
        return;
      }
    }
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: Colors.black,
      appBar: AppBar(
        backgroundColor: Colors.black,
        foregroundColor: Colors.white,
        title: const Text('扫描电脑配对二维码',
            style: TextStyle(color: Colors.white)),
      ),
      body: Stack(
        children: [
          MobileScanner(
            controller: _controller,
          ),
          // 取景框提示
          Center(
            child: Container(
              width: 240,
              height: 240,
              decoration: BoxDecoration(
                border: Border.all(color: Colors.white70, width: 2),
                borderRadius: BorderRadius.circular(16),
              ),
            ),
          ),
          const Positioned(
            bottom: 40,
            left: 0,
            right: 0,
            child: Text(
              '将电脑终端显示的二维码放入框内\n（含 http://IP:port?key=令牌）',
              textAlign: TextAlign.center,
              style: TextStyle(color: Colors.white70, fontSize: 13, height: 1.6),
            ),
          ),
        ],
      ),
    );
  }
}